// The file-browsing model Atlas and the capability chooser share: DirRows (a directory as Rows, a names scan followed by demand-driven
// metadata on a worker) and PlacesTree (the sidebar's TreeSource). Moved out of
// demo/atlas.cpp unchanged; the comments on both classes record measurements and bugs and travel with them.
// Header-only because the two binaries that use it are the only callers.
#pragma once

#include "ui.h"
#include "timing.h"

#include <dirent.h>
#include <mntent.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <fcntl.h>
#include <poll.h>
#include <sys/inotify.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <strings.h>
#include <thread>
#include <vector>

namespace aurora {
namespace ui {
namespace browse {

struct Entry {
    std::string name;
    bool dir = false;
    bool hidden = false;
    // Filled by the worker. `stated` is the only cross-thread flag and is the reason Cell() can
    // read without a lock: it is written after the fields it guards.
    std::atomic<bool> stated{false};
    off_t size = 0;
    time_t mtime = 0;
    uint64_t device = 0;
    uint64_t inode = 0;
    int64_t mtime_ns = 0;
    int64_t ctime_ns = 0;
    bool stat_ok = false;
};

struct DirectoryMediaCounts {
    uint32_t images = 0;
    uint32_t videos = 0;
    uint32_t documents = 0;
};

inline std::string human(off_t n);
inline std::string human(off_t n) {
    const char* u[] = {"B", "KB", "MB", "GB", "TB"};
    double v = (double)n;
    int i = 0;
    while (v >= 1024 && i < 4) { v /= 1024; i++; }
    char b[32];
    snprintf(b, sizeof b, i == 0 ? "%.0f %s" : "%.1f %s", v, u[i]);
    return b;
}

// The Modified column's text, docs/atlas-design.md section 5.1: "Today 12:56", "Yesterday
// 09:14", "3 Nov 14:02" for this year, "4 Mar 2025" for another -- and the time dropped when the
// column is between 96 and 119 wide.
//
// "Today" and "Yesterday" are computed against LOCAL MIDNIGHT and not against "less than 24
// hours ago", which are different claims: a file written at 23:50 is not "Today" at 00:10 the
// next morning, and a window left open overnight must not go on saying it. Midnight is found by
// taking today's broken-down time, zeroing the clock and letting mktime normalise -- subtracting
// 86,400 would be an hour wrong on the two days a year the offset changes.
//
// `now` is a parameter rather than a call to time(), because a date formatter whose answer
// depends on the wall clock is one a test can only check by waiting.
inline std::string when_relative(time_t t, float col_width, time_t now) {
    struct tm tm {};
    localtime_r(&t, &tm);
    struct tm nt {};
    localtime_r(&now, &nt);
    struct tm mid = nt;
    mid.tm_hour = mid.tm_min = mid.tm_sec = 0;
    mid.tm_isdst = -1;
    const time_t today0 = mktime(&mid);
    mid = nt;
    mid.tm_mday -= 1;
    mid.tm_hour = mid.tm_min = mid.tm_sec = 0;
    mid.tm_isdst = -1;
    const time_t yesterday0 = mktime(&mid);

    // At >= 120 the column holds the time as well; between 96 and 119 it does not, and the date
    // is what survives. The column never grows beyond its stated width, so this is a step and
    // not a continuum.
    const bool with_time = col_width >= 120;
    char clock[8];
    snprintf(clock, sizeof clock, "%02d:%02d", tm.tm_hour, tm.tm_min);
    char mon[8];
    strftime(mon, sizeof mon, "%b", &tm);
    char b[48];
    if (t >= today0)
        snprintf(b, sizeof b, with_time ? "Today %s" : "Today", clock);
    else if (t >= yesterday0)
        snprintf(b, sizeof b, with_time ? "Yesterday %s" : "Yesterday", clock);
    else if (tm.tm_year == nt.tm_year)
        // "%e" pads the day with a space, which puts the 1st to the 9th of a month half a
        // character out of line in a right-aligned column. The day is written by hand for that.
        snprintf(b, sizeof b, with_time ? "%d %s %s" : "%d %s", tm.tm_mday, mon, clock);
    else
        snprintf(b, sizeof b, "%d %s %d", tm.tm_mday, mon, 1900 + tm.tm_year);
    return b;
}
inline std::string when_relative(time_t t, float col_width = 132) {
    return when_relative(t, col_width, time(nullptr));
}

// A detached scan owns its entries until the caller publishes the whole directory.
struct DirectoryScan {
    std::string path;
    std::vector<std::unique_ptr<Entry>> entries;
    DirectoryMediaCounts media_counts;
    int error = 0;
    double elapsed_ms = 0;
    bool changed_on_disk = false;
};

inline DirectoryScan ScanDirectory(const std::string& path,
                                   const std::function<bool()>& cancelled = {}) {
    const auto start = std::chrono::steady_clock::now();
    DirectoryScan result;
    result.path = path;
    const auto close_directory = [](DIR* dir) { closedir(dir); };
    const std::unique_ptr<DIR, decltype(close_directory)> dir(opendir(path.c_str()), close_directory);
    if (!dir) {
        result.error = errno;
        return result;
    }
    while (!cancelled || !cancelled()) {
        errno = 0;
        const dirent* de = readdir(dir.get());
        if (!de) {
            result.error = errno;
            break;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        auto entry = std::make_unique<Entry>();
        entry->name = de->d_name;
        entry->dir = de->d_type == DT_DIR;
        // Network and synthetic filesystems commonly return DT_UNKNOWN. Classify those names
        // during the detached scan so their first published frame still has correct folder
        // placement and iconography. Atlas scans run on DirectoryReader's worker, never Draw.
        if (de->d_type == DT_UNKNOWN) {
            struct stat st {};
            const std::string full = path == "/" ? path + entry->name : path + "/" + entry->name;
            entry->dir = lstat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        }
        entry->hidden = de->d_name[0] == '.';
        if (!entry->dir) {
            const char* dot = strrchr(entry->name.c_str(), '.');
            if (dot) {
                const char* ext = dot + 1;
                auto one_of = [ext](const char* const* values, size_t count) {
                    for (size_t i = 0; i < count; ++i)
                        if (strcasecmp(ext, values[i]) == 0) return true;
                    return false;
                };
                static const char* const images[] = {"png", "jpg", "jpeg", "gif", "webp", "bmp", "tif", "tiff", "avif"};
                static const char* const videos[] = {"mp4", "m4v", "mov", "mkv", "webm", "avi", "ogv", "mpeg", "mpg"};
                static const char* const documents[] = {"pdf", "txt", "md", "rtf", "doc", "docx", "odt", "xls", "xlsx", "ppt", "pptx"};
                if (one_of(images, sizeof(images) / sizeof(images[0]))) ++result.media_counts.images;
                else if (one_of(videos, sizeof(videos) / sizeof(videos[0]))) ++result.media_counts.videos;
                else if (one_of(documents, sizeof(documents) / sizeof(documents[0]))) ++result.media_counts.documents;
            }
        }
        result.entries.push_back(std::move(entry));
    }
    result.elapsed_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
    return result;
}

// One scan can run and one request can wait. A new request replaces the waiting one and
// cancels the running scan between filesystem calls. While a directory is current, the worker
// also watches its metadata and rescans after external changes. A result posted just before
// cancellation can still be queued for the UI, so the consumer checks IsCurrent before commit.
class DirectoryReader {
public:
    using Ready = std::function<void(uint64_t, DirectoryScan)>;
    static constexpr size_t kMaxChildWatches = 512;
    enum class WatchPolicy { Automatic, Polling };

private:
    struct RequestData {
        uint64_t generation;
        std::string path;
    };

    struct State {
        Ready ready;
        WatchPolicy watch_policy = WatchPolicy::Automatic;
        std::mutex mu;
        std::condition_variable wake;
        std::optional<RequestData> pending;
        std::atomic<uint64_t> generation{0};
        bool stopping = false;
        bool worker_finished = false;
        std::mutex callback_mu;
        bool callback_stopped = false;
#ifdef __linux__
        int wake_pipe[2] = {-1, -1};
#endif
        ~State() {
#ifdef __linux__
            if (wake_pipe[0] >= 0) close(wake_pipe[0]);
            if (wake_pipe[1] >= 0) close(wake_pipe[1]);
#endif
        }
    };

public:

    // Automatic uses bounded inotify where available; Polling is useful for filesystems whose event
    // notifications are absent or unreliable, and follows the same worker-side metadata fallback.
    explicit DirectoryReader(Ready ready, WatchPolicy watch_policy = WatchPolicy::Automatic)
        : state_(std::make_shared<State>()) {
        state_->ready = std::move(ready);
        state_->watch_policy = watch_policy;
#ifdef __linux__
        if (pipe2(state_->wake_pipe, O_CLOEXEC | O_NONBLOCK) != 0)
            state_->wake_pipe[0] = state_->wake_pipe[1] = -1;
#endif
        worker_ = std::thread([state = state_] {
            Run(state);
            {
                std::lock_guard<std::mutex> lock(state->mu);
                state->worker_finished = true;
            }
            state->wake.notify_all();
        });
    }
    ~DirectoryReader() { Stop(); }

    void Request(std::string path) {
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            if (state_->stopping) return;
            state_->pending = RequestData{++state_->generation, std::move(path)};
#ifdef __linux__
            WakeWorker(state_);
#endif
        }
        state_->wake.notify_one();
    }

    bool IsCurrent(uint64_t generation) const {
        return state_ && generation == state_->generation.load();
    }

    // Deferred UI work must not retain a reference to this reader: Stop can now return while a
    // remote filesystem syscall is still blocked in the detached worker.
    std::function<bool(uint64_t)> CurrentChecker() const {
        std::weak_ptr<State> weak = state_;
        return [weak](uint64_t generation) {
            const auto state = weak.lock();
            return state && generation == state->generation.load();
        };
    }

    void Stop() {
        {
            std::lock_guard<std::mutex> callback_lock(state_->callback_mu);
            state_->callback_stopped = true;
        }
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            state_->stopping = true;
            ++state_->generation;
#ifdef __linux__
            WakeWorker(state_);
#endif
        }
        state_->wake.notify_one();
        if (worker_.joinable()) {
            bool finished = false;
            if (worker_.get_id() != std::this_thread::get_id()) {
                std::unique_lock<std::mutex> lock(state_->mu);
                finished = state_->wake.wait_for(lock, timing::kDirectoryWorkerStopWait,
                                                  [state = state_] { return state->worker_finished; });
            }
            if (finished) worker_.join();
            else worker_.detach();
        }
    }

private:
    struct DirectorySignature {
        int error = 0;
        dev_t device = 0;
        ino_t inode = 0;
        off_t size = 0;
        time_t mtime_sec = 0;
        long mtime_nsec = 0;
        time_t ctime_sec = 0;
        long ctime_nsec = 0;
        bool operator==(const DirectorySignature&) const = default;
    };

    static DirectorySignature Signature(const std::string& path) {
        struct stat st {};
        if (stat(path.c_str(), &st) != 0) return DirectorySignature{.error = errno};
        return DirectorySignature{.device = st.st_dev,
                                  .inode = st.st_ino,
                                  .size = st.st_size,
                                  .mtime_sec = st.st_mtim.tv_sec,
                                  .mtime_nsec = st.st_mtim.tv_nsec,
                                  .ctime_sec = st.st_ctim.tv_sec,
                                  .ctime_nsec = st.st_ctim.tv_nsec};
    }

    // Polling filesystems have no event stream to coalesce. Wait for the directory identity and
    // timestamps to settle before publishing a snapshot, checking cancellation at short intervals
    // so navigation remains responsive. This also covers Linux when inotify is unavailable or
    // reports an overflow instead of usable events.
    static bool SettleSignature(const std::string& path,
                                const std::function<bool()>& cancelled) {
        constexpr auto quiet = timing::kDirectorySettleQuiet;
        constexpr auto maximum = timing::kDirectorySettleMaximum;
        const auto started = std::chrono::steady_clock::now();
        auto last_change = started;
        DirectorySignature previous = Signature(path);
        while (!cancelled || !cancelled()) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_change >= quiet || now - started >= maximum) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (cancelled && cancelled()) return false;
            const DirectorySignature current = Signature(path);
            if (current != previous) {
                previous = current;
                last_change = std::chrono::steady_clock::now();
            }
        }
        return false;
    }

#ifdef __linux__
    struct ChildSignature {
        int error = 0;
        uint64_t hash = 1469598103934665603ULL;
        size_t entries = 0;
        bool operator==(const ChildSignature&) const = default;
    };

    static ChildSignature ChildrenSignature(const std::string& path,
                                            const std::function<bool()>& cancelled) {
        ChildSignature result;
        DIR* dir = opendir(path.c_str());
        if (!dir) { result.error = errno; return result; }
        const auto mix = [&result](const void* data, size_t size) {
            const auto* bytes = static_cast<const uint8_t*>(data);
            for (size_t i = 0; i < size; ++i) {
                result.hash ^= bytes[i];
                result.hash *= 1099511628211ULL;
            }
        };
        while (!cancelled || !cancelled()) {
            errno = 0;
            dirent* entry = readdir(dir);
            if (!entry) { result.error = errno; break; }
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
            ++result.entries;
            mix(entry->d_name, strlen(entry->d_name) + 1);
            struct stat st {};
            const int rc = fstatat(dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW);
            mix(&rc, sizeof(rc));
            if (rc == 0) {
                mix(&st.st_mode, sizeof(st.st_mode));
                mix(&st.st_dev, sizeof(st.st_dev));
                mix(&st.st_ino, sizeof(st.st_ino));
                mix(&st.st_size, sizeof(st.st_size));
                mix(&st.st_mtim.tv_sec, sizeof(st.st_mtim.tv_sec));
                mix(&st.st_mtim.tv_nsec, sizeof(st.st_mtim.tv_nsec));
                mix(&st.st_ctim.tv_sec, sizeof(st.st_ctim.tv_sec));
                mix(&st.st_ctim.tv_nsec, sizeof(st.st_ctim.tv_nsec));
            } else {
                const int error = errno;
                mix(&error, sizeof(error));
            }
        }
        closedir(dir);
        return result;
    }

#ifdef __linux__
    // Filesystems without a usable event stream can update a child in place without changing
    // the parent directory timestamps. Settle the same child fingerprint used by the fallback
    // watcher, alongside the directory identity, before publishing its snapshot.
    static bool SettleChildren(const std::string& path,
                               const std::function<bool()>& cancelled) {
        constexpr auto quiet = timing::kDirectorySettleQuiet;
        constexpr auto maximum = timing::kDirectorySettleMaximum;
        const auto started = std::chrono::steady_clock::now();
        auto last_change = started;
        DirectorySignature previous_directory = Signature(path);
        ChildSignature previous_children = ChildrenSignature(path, cancelled);
        while (!cancelled || !cancelled()) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_change >= quiet || now - started >= maximum) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (cancelled && cancelled()) return false;
            const DirectorySignature current_directory = Signature(path);
            const ChildSignature current_children = ChildrenSignature(path, cancelled);
            if (cancelled && cancelled()) return false;
            if (current_directory != previous_directory || current_children != previous_children) {
                previous_directory = current_directory;
                previous_children = current_children;
                last_change = std::chrono::steady_clock::now();
            }
        }
        return false;
    }
#endif

    static void WakeWorker(const std::shared_ptr<State>& state) {
        if (state->wake_pipe[1] < 0) return;
        const uint8_t byte = 1;
        const ssize_t ignored = write(state->wake_pipe[1], &byte, sizeof(byte));
        (void)ignored; // A full nonblocking pipe is already readable.
    }

    static bool DrainFd(int fd) {
        uint8_t buffer[4096];
        bool read_any = false;
        for (;;) {
            const ssize_t n = read(fd, buffer, sizeof(buffer));
            if (n > 0) { read_any = true; continue; }
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        return read_any;
    }

    // Coalesce editor-style atomic saves (create temporary, rename over the old name, remove
    // backup) before publishing a directory snapshot. Without this quiet period a short-lived
    // missing name can be surfaced to Atlas as an external deletion even though the replacement
    // lands moments later. The wait is bounded, runs only on the directory worker, and navigation
    // wakes it through wake_pipe_ so a stale directory never delays the next request.
    static bool SettleEvents(int watch_fd, int wake_fd,
                             const std::function<bool()>& cancelled) {
        constexpr auto quiet = timing::kDirectorySettleQuiet;
        // Keep an ordinary delete responsive even while unrelated writes continue in the folder.
        // The 90 ms quiet period still coalesces the common temp-write/rename save sequence.
        constexpr auto maximum = timing::kDirectorySettleMaximum;
        const auto started = std::chrono::steady_clock::now();
        auto last_event = started;
        while (!cancelled || !cancelled()) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_event >= quiet || now - started >= maximum) return true;
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::min(quiet - (now - last_event), maximum - (now - started)));
            struct pollfd fds[2] = {};
            const nfds_t count = wake_fd >= 0 ? 2 : 1;
            if (wake_fd >= 0) fds[0] = {wake_fd, POLLIN, 0};
            fds[count - 1] = {watch_fd, POLLIN, 0};
            int polled;
            do { polled = poll(fds, count, static_cast<int>(remaining.count())); }
            while (polled < 0 && errno == EINTR);
            if (cancelled && cancelled()) return false;
            if (wake_fd >= 0 && (fds[0].revents & POLLIN)) DrainFd(wake_fd);
            if (fds[count - 1].revents & POLLIN) {
                DrainFd(watch_fd);
                last_event = std::chrono::steady_clock::now();
            }
            if (polled < 0) return true; // fall back to the immediate snapshot on poll failure
        }
        return false;
    }

    static int WatchDirectory(const std::string& path, bool* watches_children) {
        if (watches_children) *watches_children = false;
        const int fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
        if (fd < 0) return -1;
        constexpr uint32_t mask = IN_ATTRIB | IN_CLOSE_WRITE | IN_CREATE | IN_DELETE |
            IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF;
        if (inotify_add_watch(fd, path.c_str(), mask) < 0) {
            close(fd);
            return -1;
        }
        // A single open folder should not consume an unbounded slice of the process-wide inotify
        // watch limit. The parent watch still catches name changes; the worker fingerprint below
        // covers child metadata when this bounded set is incomplete.
        size_t child_watches = 0;
        bool complete = true;
        DIR* dir = opendir(path.c_str());
        if (!dir) {
            complete = false;
        } else {
            constexpr uint32_t child_mask = IN_ATTRIB | IN_CLOSE_WRITE | IN_MODIFY |
                IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF;
            const int parent_fd = dirfd(dir);
            while (dirent* entry = readdir(dir)) {
                if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
                if (child_watches >= kMaxChildWatches) {
                    complete = false;
                    break;
                }
                struct stat st {};
                if (fstatat(parent_fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                    complete = false;
                    continue;
                }
                // Watching the link target would miss replacement of the link itself and could
                // bind the monitor to an unrelated tree. Parent events already report link
                // replacement; only regular children and directories need direct content watches.
                if (S_ISLNK(st.st_mode)) continue;
                const std::string child = path == "/" ? path + entry->d_name
                                                       : path + "/" + entry->d_name;
                if (inotify_add_watch(fd, child.c_str(), child_mask) < 0) {
                    complete = false;
                    // ENOSPC means the kernel's inotify watch budget is exhausted. More add calls
                    // cannot improve this set; stop and use the periodic metadata fingerprint.
                    if (errno == ENOSPC) break;
                } else {
                    ++child_watches;
                }
            }
            closedir(dir);
        }
        if (watches_children) *watches_children = complete;
        return fd;
    }
#endif

    static void Run(std::shared_ptr<State> state) {
        auto& mu_ = state->mu;
        auto& wake_ = state->wake;
        auto& pending_ = state->pending;
        auto& stopping_ = state->stopping;
        auto& watch_policy_ = state->watch_policy;
#ifdef __linux__
        auto& wake_pipe_ = state->wake_pipe;
#endif
        const auto IsCurrent = [state](uint64_t generation) {
            return generation == state->generation.load();
        };
        const auto ready_ = [state](uint64_t generation, DirectoryScan result) {
            std::lock_guard<std::mutex> lock(state->callback_mu);
            if (state->callback_stopped || state->generation.load() != generation) return;
            if (state->ready) state->ready(generation, std::move(result));
        };
        for (;;) {
            std::unique_lock<std::mutex> lock(mu_);
            wake_.wait(lock, [state] { return state->stopping || state->pending.has_value(); });
            if (stopping_) return;
            RequestData request = std::move(*pending_);
            pending_.reset();
            lock.unlock();

            if (!IsCurrent(request.generation)) continue;
            auto signature = Signature(request.path);
#ifdef __linux__
            // Install before scanning so an edit made while the initial names are enumerated
            // remains queued and causes a follow-up scan/metadata refresh.
            bool watches_children = false;
            int watch_fd = watch_policy_ == WatchPolicy::Automatic
                ? WatchDirectory(request.path, &watches_children) : -1;
            auto child_signature = watch_fd < 0 || !watches_children
                ? ChildrenSignature(request.path, [&] { return !IsCurrent(request.generation); })
                : ChildSignature{};
            // The fallback is deliberately slower than inotify. A complete fingerprint performs
            // one metadata lookup per entry; adapt its cadence to the current row count to avoid
            // hammering large/network folders while keeping small folders fresh.
            auto child_check_interval = (child_signature.entries < 256 ? timing::kSmallDirectoryFingerprint : timing::kLargeDirectoryFingerprint);
            auto last_child_check = std::chrono::steady_clock::now();
            bool force_child_rescan = false;
#endif
            auto result = ScanDirectory(request.path, [&] { return !IsCurrent(request.generation); });
            if (IsCurrent(request.generation)) ready_(request.generation, std::move(result));

            // Keep monitoring the current directory without touching entries on the UI thread.
                // Linux watches the directory and each direct child, so entry changes and writes
                // to existing files both trigger a rescan. Child fingerprints remain the fallback
                // when inotify is unavailable or the watch limit prevents a complete watch set.
            while (IsCurrent(request.generation)) {
#ifdef __linux__
                bool notified = false;
                bool watch_failed = false;
                if (watch_fd >= 0) {
                    struct pollfd fds[2] = {};
                    const nfds_t count = wake_pipe_[0] >= 0 ? 2 : 1;
                    if (wake_pipe_[0] >= 0) fds[0] = {wake_pipe_[0], POLLIN, 0};
                    fds[count - 1] = {watch_fd, POLLIN, 0};
                    int polled;
                    do { polled = poll(fds, count, 75); } while (polled < 0 && errno == EINTR);
                    if (wake_pipe_[0] >= 0 && (fds[0].revents & POLLIN)) DrainFd(wake_pipe_[0]);
                    if (fds[count - 1].revents & POLLIN) notified = DrainFd(watch_fd);
                    watch_failed = polled < 0 ||
                        (fds[count - 1].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0;
                } else
#endif
                {
                    std::unique_lock<std::mutex> watch_lock(mu_);
                    wake_.wait_for(watch_lock, timing::kDirectorySignaturePoll, [state, &request] {
                        return state->stopping || state->pending.has_value() ||
                               state->generation.load() != request.generation;
                    });
                }
#ifdef __linux__
                if (watch_failed) {
                    // A failed inotify descriptor no longer guarantees child updates. Re-arm it
                    // and rescan now; if the watch limit or filesystem still prevents a complete
                    // set, the existing periodic child fingerprint becomes the active fallback.
                    close(watch_fd);
                    watch_fd = watch_policy_ == WatchPolicy::Automatic
                        ? WatchDirectory(request.path, &watches_children) : -1;
                    child_signature = watch_fd < 0 || !watches_children
                        ? ChildrenSignature(request.path, [&] { return !IsCurrent(request.generation); })
                        : ChildSignature{};
                    child_check_interval = (child_signature.entries < 256 ? timing::kSmallDirectoryFingerprint : timing::kLargeDirectoryFingerprint);
                    last_child_check = std::chrono::steady_clock::now();
                    notified = true;
                }
                {
                    std::lock_guard<std::mutex> watch_lock(mu_);
                    if (stopping_) {
                        if (watch_fd >= 0) close(watch_fd);
                        return;
                    }
                    if (pending_.has_value() || !IsCurrent(request.generation)) {
                        if (watch_fd >= 0) close(watch_fd);
                        break;
                    }
                }
#else
                {
                    std::lock_guard<std::mutex> watch_lock(mu_);
                    if (stopping_) return;
                    if (pending_.has_value() || !IsCurrent(request.generation)) break;
                }
#endif
                const DirectorySignature current = Signature(request.path);
                bool changed = current != signature;
#ifdef __linux__
                changed = changed || notified || force_child_rescan;
                force_child_rescan = false;
                const ChildSignature children_before_scan = notified
                    ? ChildrenSignature(request.path, [&] { return !IsCurrent(request.generation); })
                    : ChildSignature{};
                // Some network and synthetic filesystems do not support inotify. On that slower
                // path, compare child metadata on the worker periodically so editing an existing
                // file still refreshes its size/date without adding work to ordinary local folders.
                const auto now = std::chrono::steady_clock::now();
                if ((watch_fd < 0 || !watches_children) &&
                    now - last_child_check >= child_check_interval) {
                    last_child_check = now;
                    auto latest_children = ChildrenSignature(
                        request.path, [&] { return !IsCurrent(request.generation); });
                    if (IsCurrent(request.generation) && latest_children != child_signature)
                        changed = true;
                    child_signature = latest_children;
                    child_check_interval = (child_signature.entries < 256 ? timing::kSmallDirectoryFingerprint : timing::kLargeDirectoryFingerprint);
                }
                // Settling is event-driven. Running the fingerprint wait on every 75ms polling
                // wake would repeatedly enumerate a large network directory even when unchanged.
                if (changed) {
                    const auto cancelled = [&] { return !IsCurrent(request.generation); };
                    const bool settled = notified && watch_fd >= 0
                        ? SettleEvents(watch_fd, wake_pipe_[0], cancelled)
                        : ((watch_fd < 0 || !watches_children)
                               ? SettleChildren(request.path, cancelled)
                               : SettleSignature(request.path, cancelled));
                    if (!settled) break;
                }
#endif
                if (!changed) {
                    signature = current;
                    continue;
                }
                const DirectorySignature scan_signature = current;
                auto refreshed = ScanDirectory(request.path, [&] { return !IsCurrent(request.generation); });
                refreshed.changed_on_disk = true;
                const DirectorySignature after_scan = Signature(request.path);
                if (IsCurrent(request.generation)) ready_(request.generation, std::move(refreshed));
#ifdef __linux__
                if (notified && IsCurrent(request.generation)) {
                    // The scan may have added or removed names. Rebuild child watches alongside
                    // the published snapshot so newly-created files are observed too.
                    close(watch_fd);
                    watch_fd = watch_policy_ == WatchPolicy::Automatic
                        ? WatchDirectory(request.path, &watches_children) : -1;
                    child_signature = watch_fd < 0 || !watches_children
                        ? ChildrenSignature(request.path, [&] { return !IsCurrent(request.generation); })
                        : ChildSignature{};
                    child_check_interval = (child_signature.entries < 256 ? timing::kSmallDirectoryFingerprint : timing::kLargeDirectoryFingerprint);
                    // Compare even when the bounded child-watch set is incomplete. A write to an
                    // unwatched child can race the scan after the event that triggered it; carrying
                    // the post-scan fingerprint forward without this comparison would make that
                    // write the new baseline and could leave the published snapshot stale.
                    const ChildSignature children_after_watch = ChildrenSignature(
                        request.path, [&] { return !IsCurrent(request.generation); });
                    force_child_rescan = IsCurrent(request.generation) &&
                                         children_after_watch != children_before_scan;
                    last_child_check = std::chrono::steady_clock::now();
                }
#endif
                // Keep the pre-scan signature when the directory changed while it was being
                // read. The next short poll then sees the mismatch and queues a fresh coherent
                // snapshot instead of treating the newer signature as already represented.
                signature = after_scan == scan_signature ? after_scan : scan_signature;
            }
#ifdef __linux__
            if (watch_fd >= 0) close(watch_fd);
#endif
        }
    }

    std::shared_ptr<State> state_;
    std::thread worker_;
};

class DirRows : public Rows {
    struct CachedThumbnail {
        std::string version;
        std::shared_ptr<const RasterThumbnail> image;
    };

public:
    // The chooser still opens synchronously. Atlas publishes a detached scan on its UI thread.
    double Open(const std::string& path) {
        auto result = ScanDirectory(path);
        const double elapsed = result.elapsed_ms;
        Commit(std::move(result));
        return elapsed;
    }

    void Commit(DirectoryScan result) {
        std::lock_guard<std::mutex> lock(mu_);
        generation_++;
        stated_ = 0;
        media_counts_ = result.media_counts;
        e_ = std::move(result.entries);
        path_ = std::move(result.path);
        sort_locked(e_);
        rebuild_view_locked();
    }

    // The filter is a view over what readdir already gave us, not a re-read. Re-running readdir
    // per keystroke would be slower and also wrong, because the directory can change between
    // keystrokes and the list would jump.
    void SetFilter(const std::string& f) {
        std::lock_guard<std::mutex> g(mu_);
        if (f == filter_) return;
        // Substring matches are monotonic when the query is extended: every name matching the
        // longer query already matched the shorter one. Filter the current result in place so
        // typing through a long directory does not rescan every entry for every character.
        // Clearing, replacing or broadening the query still rebuilds from the full entry list.
        const bool narrowing = !filter_.empty() && f.size() > filter_.size() &&
                               strncasecmp(f.c_str(), filter_.c_str(), filter_.size()) == 0;
        filter_ = f;
        if (narrowing) {
            view_.erase(std::remove_if(view_.begin(), view_.end(), [&](int i) {
                return i < 0 || i >= static_cast<int>(e_.size()) ||
                       !strcasestr(e_[i]->name.c_str(), filter_.c_str());
            }), view_.end());
        } else {
            rebuild_view_locked();
        }
    }

    /// Show dotfiles, or not. Ctrl+H, as in every file manager.
    void SetShowHidden(bool on) {
        std::lock_guard<std::mutex> g(mu_);
        show_hidden_ = on;
        rebuild_view_locked();
    }
    bool ShowHidden() const {
        std::lock_guard<std::mutex> g(mu_);
        return show_hidden_;
    }

    int Count() const override {
        std::lock_guard<std::mutex> g(mu_);
        return (filter_.empty() && show_hidden_) ? (int)e_.size() : (int)view_.size();
    }
    int Columns() const override { return 3; }
    float ColumnWidth(int c) const override { return c == 0 ? 320 : (c == 1 ? 110 : 160); }
    std::string ColumnTitle(int c) const override {
        return c == 0 ? "Name" : (c == 1 ? "Size" : "Modified");
    }

    // The columns of docs/atlas-design.md section 5.1, which is what makes "Modified cut off
    // mid-value" -- the loudest defect in the frame this replaces -- impossible: Name is the
    // only flexible column, so it absorbs every spare pixel; Size and Modified are fixed and are
    // either drawn whole or dropped (SolveColumns); and Modified only appears once the list is
    // 600 wide, rather than appearing as a sliver at 400.
    //
    // ColumnWidth() above is left alone deliberately. It is the input to Rows::Column's DEFAULT,
    // which every other source still uses; this override is what the widget lays out from.
    ColumnSpec Column(int c) const override {
        ColumnSpec s;
        s.title = ColumnTitle(c);
        switch (c) {
            case 0: s.width = 320; s.min = 160; s.flex = 1; break;
            case 1: s.width = 84;  s.min = 72;  s.align = Align::Right; break;
            default: s.width = 132; s.min = 96; s.align = Align::Right; s.visible_from = 600; break;
        }
        return s;
    }

    CellValue Cell(int row, int col) const override {
        std::lock_guard<std::mutex> g(mu_);
        const int i = map(row);
        if (i < 0) return CellValue{};
        const Entry& en = *e_[i];
        if (col == 0) {
            CellValue v;
            v.state = CellState::Ready;        // the name came from readdir: always known
            v.text = en.dir ? en.name + "/" : en.name;
            return v;
        }
        // A folder's size is KNOWN the moment readdir names it: it is an em dash, and it does
        // not depend on an lstat. Waiting for the stat to draw it left a column of blanks beside
        // every folder for as long as the worker took, which is a known value drawn as nothing
        // (C1.3). The dash is U+2014 and not "--", which is the design's own distinction.
        if (col == 1 && en.dir) return CellValue{CellState::Ready, "\xe2\x80\x94"};
        if (!en.stated.load(std::memory_order_acquire)) return CellValue{};   // Pending
        CellValue v;
        v.state = CellState::Ready;
        // The Modified column is 132 wide or it is not drawn at all (a fixed column either fits
        // whole or is dropped), so the format is the wide one. The width is passed rather than
        // assumed so the step-down is reachable the day a column resize lands.
        v.text = col == 1 ? human(en.size) : when_relative(en.mtime, 132);
        return v;
    }

    // The list tells us what it is looking at. A worker that finds the range has moved on simply
    // stops: that is how navigating away cancels, with no cancellation token to forget to check.
    void Want(int first, int last) override {
        std::lock_guard<std::mutex> g(mu_);
        want_first_ = first;
        want_last_ = last;
    }

    // Row index to entry index. Called with the lock held.
    int map(int row) const {
        if (filter_.empty() && show_hidden_) return (row >= 0 && row < (int)e_.size()) ? row : -1;
        if (row < 0 || row >= (int)view_.size()) return -1;
        const int i = view_[row];
        return (i >= 0 && i < (int)e_.size()) ? i : -1;
    }

    // Called from the WORKER thread when stat results land. Must be safe to call off the main
    // thread; Window::InvalidateThreadsafe is.
    void SetOnChange(std::function<void()> f) { on_change_ = std::move(f); }

    void StartWorker() {
        worker_ = std::thread([this] {
            while (!stop_.load()) {
                int f, l, gen;
                std::string path;
                {
                    std::lock_guard<std::mutex> g(mu_);
                    f = want_first_; l = want_last_; gen = generation_; path = path_;
                }
                bool did = false;
                for (int row = f; row <= l; row++) {
                    std::string name;
                    int i = -1;
                    {
                        std::lock_guard<std::mutex> g(mu_);
                        if (gen != generation_) break;          // navigated away: drop the work
                        i = map(row);                           // the worker follows the FILTER
                        if (i < 0) continue;
                        if (e_[i]->stated.load(std::memory_order_relaxed)) continue;
                        name = e_[i]->name;
                    }
                    struct stat st;
                    const std::string full = path + "/" + name;
                    const bool okst = lstat(full.c_str(), &st) == 0;
                    {
                        std::lock_guard<std::mutex> g(mu_);
                        if (gen != generation_ || i >= (int)e_.size()) break;
                        e_[i]->stat_ok = okst;
                        if (okst) {
                            e_[i]->size = st.st_size;
                            e_[i]->mtime = st.st_mtime;
                            e_[i]->device = static_cast<uint64_t>(st.st_dev);
                            e_[i]->inode = static_cast<uint64_t>(st.st_ino);
                            e_[i]->mtime_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
                            e_[i]->ctime_ns = static_cast<int64_t>(st.st_ctim.tv_sec) * 1000000000LL + st.st_ctim.tv_nsec;
                        }
                        e_[i]->stated.store(true, std::memory_order_release);
                        stated_++;
                    }
                    did = true;
                }
                // Sorting by size or time means sorting on values the worker is still
                // learning, so the order has to be re-applied as they land. Sorting by name
                // does not, and re-sorting a large directory per batch for nothing would be
                // the expensive mistake.
                if (did) {
                    bool by_stat;
                    {
                        std::lock_guard<std::mutex> g(mu_);
                        by_stat = sort_col_ != 0;
                    }
                    if (by_stat) Resort();
                }
                // Tell the window something landed. Without this the sizes and dates arrived and
                // were never drawn: the listing looked like it had failed to load, and clicking
                // any toolbar button "fixed" it by forcing a frame.
                if (did && on_change_) on_change_();
                if (!did) std::this_thread::sleep_for(std::chrono::milliseconds(4));
            }
        });
    }
    void Stop() {
        stop_ = true;
        if (worker_.joinable()) worker_.join();
    }
    // ---- sorting ----
    //
    // Directories first, always, whichever column and whichever direction. Every file manager
    // does this and the reason is navigational: the folders are the map, and a reversed sort
    // that buried them under three thousand files would make going anywhere a search.
    //
    // Size and time sort on the NUMBER, not on "4.0 KB" and not on a formatted date. Sorting the
    // displayed text is how a listing ends up with 10 B after 9 KB.
    int SortColumn() const override { return sort_col_; }
    bool SortAscending() const override { return sort_asc_; }

    void Sort(int col, bool ascending) override {
        {
            std::lock_guard<std::mutex> g(mu_);
            sort_col_ = col;
            sort_asc_ = ascending;
        }
        Resort();
    }

    // Re-apply the current order to the rows we already have. Used by Sort and by the worker
    // when it has learned enough to change the answer.
    void Resort() {
        std::lock_guard<std::mutex> g(mu_);
        sort_locked(e_);
        rebuild_view_locked();
    }

    void SetManualOrder(const std::vector<std::string>& identities) {
        std::lock_guard<std::mutex> g(mu_);
        manual_order_.clear();
        for (size_t i = 0; i < identities.size(); ++i) manual_order_.emplace(identities[i], i);
        manual_ = true;
        sort_locked(e_);
        rebuild_view_locked();
    }
    bool ManualOrderEnabled() const { std::lock_guard<std::mutex> g(mu_); return manual_; }
    std::vector<std::string> ManualOrder() const {
        std::lock_guard<std::mutex> g(mu_);
        std::vector<std::string> out; out.reserve(e_.size());
        for (const auto& item : e_) out.push_back(path_ == "/" ? path_ + item->name : path_ + "/" + item->name);
        return out;
    }
    std::string Path() const { std::lock_guard<std::mutex> g(mu_); return path_; }
    DirectoryMediaCounts MediaCounts() const {
        std::lock_guard<std::mutex> g(mu_);
        return media_counts_;
    }

    // Validate a captured direct-child identity without following a replacement symlink. Menus
    // are built on a deferred UI task, during which the directory watcher may publish a new order.
    bool ContainsIdentity(const std::string& identity) const {
        std::string parent, name;
        {
            std::lock_guard<std::mutex> g(mu_);
            if (identity.empty() || identity.find('\0') != std::string::npos) return false;
            const std::string prefix = path_ == "/" ? "/" : path_ + "/";
            if (identity.rfind(prefix, 0) != 0) return false;
            name = identity.substr(prefix.size());
            if (name.empty() || name.find('/') != std::string::npos || name == "." || name == "..")
                return false;
            parent = path_;
        }
        const int fd = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) return false;
        struct stat st {};
        const bool exists = fstatat(fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0;
        close(fd);
        return exists;
    }

    size_t MissingCount(const DirectoryScan& newer) const {
        std::lock_guard<std::mutex> g(mu_);
        if (path_ != newer.path || newer.error != 0) return 0;
        std::set<std::string> names;
        for (const auto& entry : newer.entries) names.insert(entry->name);
        return static_cast<size_t>(std::count_if(e_.begin(), e_.end(), [&](const auto& entry) {
            return names.find(entry->name) == names.end();
        }));
    }

    void ClearManualOrder() {
        std::lock_guard<std::mutex> g(mu_);
        manual_ = false;
        manual_order_.clear();
        sort_locked(e_);
        rebuild_view_locked();
    }
    void MoveManual(const std::string& identity, const std::string& before) {
        MoveManual(std::vector<std::string>{identity}, before);
    }
    void MoveManual(const std::vector<std::string>& identities, const std::string& before) {
        std::lock_guard<std::mutex> g(mu_);
        if (!manual_ || identities.empty()) return;
        std::vector<std::string> order, moving, remaining;
        order.reserve(e_.size());
        moving.reserve(identities.size());
        remaining.reserve(e_.size());
        for (const auto& item : e_) {
            const std::string full = path_ == "/" ? path_ + item->name : path_ + "/" + item->name;
            order.push_back(full);
        }
        for (const auto& identity : order) {
            if (std::find(identities.begin(), identities.end(), identity) != identities.end())
                moving.push_back(identity);
            else
                remaining.push_back(identity);
        }
        if (moving.empty() || std::find(moving.begin(), moving.end(), before) != moving.end()) return;
        auto to = before.empty() ? remaining.end() : std::find(remaining.begin(), remaining.end(), before);
        if (!before.empty() && to == remaining.end()) return;
        remaining.insert(to, moving.begin(), moving.end());
        manual_order_.clear();
        for (size_t i = 0; i < remaining.size(); ++i) manual_order_.emplace(remaining[i], i);
        sort_locked(e_);
        rebuild_view_locked();
    }

    // The size of one row, for a selection total. Zero when the lstat has not landed, which is
    // honest: a running total that counted unknown rows as something would be a wrong number
    // shown confidently.
    off_t RowSize(int row) const {
        std::lock_guard<std::mutex> g(mu_);
        const int i = map(row);
        if (i < 0) return 0;
        return e_[i]->stated.load(std::memory_order_acquire) && !e_[i]->dir ? e_[i]->size : 0;
    }

    int stated() const { std::lock_guard<std::mutex> g(mu_); return stated_; }
    int Total() const { std::lock_guard<std::mutex> g(mu_); return (int)e_.size(); }

    // A row's identity is independent of its current position and of metadata arriving later.
    // Names are unique within one directory, including while the stat worker is still running.
    std::string Identity(int row) const {
        std::lock_guard<std::mutex> g(mu_);
        const int i = map(row);
        if (i < 0) return {};
        return path_ == "/" ? path_ + e_[i]->name : path_ + "/" + e_[i]->name;
    }

    // A filesystem version for a visible row, available only after the detached metadata worker
    // has stated it. This lets a file operation pin the item the user selected before handing
    // paths to a background worker; path equality alone does not survive replacement.
    std::string EntryVersion(int row) const {
        std::lock_guard<std::mutex> g(mu_);
        const int i = map(row);
        if (i < 0 || !e_[i]->stated.load(std::memory_order_acquire) || !e_[i]->stat_ok)
            return {};
        const Entry& e = *e_[i];
        return std::to_string(e.device) + ":" + std::to_string(e.inode) + ":" +
               std::to_string(static_cast<int64_t>(e.size)) + ":" +
               std::to_string(e.mtime_ns) + ":" + std::to_string(e.ctime_ns);
    }

    // A path is a stable row identity, but not a stable preview identity: an image can be replaced
    // in place while keeping its name. Use the worker's lstat result so callers can invalidate a
    // cached preview without doing filesystem I/O in Draw(). Empty means metadata has not landed,
    // the entry could not be stated, or the row is not a regular preview candidate.
    std::string ThumbnailVersion(int row) const {
        std::lock_guard<std::mutex> g(mu_);
        const int i = map(row);
        if (i < 0 || e_[i]->dir || !e_[i]->stated.load(std::memory_order_acquire) || !e_[i]->stat_ok)
            return {};
        const Entry& e = *e_[i];
        return std::to_string(e.device) + ":" + std::to_string(e.inode) + ":" +
               std::to_string(static_cast<int64_t>(e.size)) + ":" +
               std::to_string(e.mtime_ns) + ":" + std::to_string(e.ctime_ns);
    }
    int RowForIdentity(const std::string& identity) const {
        std::lock_guard<std::mutex> g(mu_);
        if (identity.empty()) return -1;
        for (int row = 0; row < (filter_.empty() && show_hidden_ ? (int)e_.size() : (int)view_.size()); ++row) {
            const int i = map(row);
            if (i >= 0) {
                const std::string key = path_ == "/" ? path_ + e_[i]->name
                                                      : path_ + "/" + e_[i]->name;
                if (key == identity) return row;
            }
        }
        return -1;
    }

    std::shared_ptr<const RasterThumbnail> Thumbnail(int row) const override {
        std::lock_guard<std::mutex> g(mu_);
        const int i = map(row);
        if (i < 0) return {};
        const std::string key = path_ == "/" ? path_ + e_[i]->name
                                               : path_ + "/" + e_[i]->name;
        const auto it = thumbnails_.find(key);
        if (it == thumbnails_.end() || !e_[i]->stat_ok ||
            !e_[i]->stated.load(std::memory_order_acquire))
            return {};
        const Entry& e = *e_[i];
        const std::string version = std::to_string(e.device) + ":" + std::to_string(e.inode) + ":" +
                                    std::to_string(static_cast<int64_t>(e.size)) + ":" +
                                    std::to_string(e.mtime_ns) + ":" + std::to_string(e.ctime_ns);
        return it->second.version == version ? it->second.image
                                             : std::shared_ptr<const RasterThumbnail>{};
    }

    float GalleryAspectRatio(int row) const override {
        const float fallback = Rows::GalleryAspectRatio(row);
        const auto thumbnail = Thumbnail(row);
        if (!thumbnail || thumbnail->width <= 0 || thumbnail->height <= 0) return fallback;
        return std::clamp(static_cast<float>(thumbnail->width) /
                          static_cast<float>(thumbnail->height), 0.55f, 1.8f);
    }

    void SetThumbnail(const std::string& identity, const std::string& version,
                      std::shared_ptr<const RasterThumbnail> thumbnail) {
        if (!thumbnail || identity.empty() || version.empty()) return;
        std::function<void()> changed;
        {
            std::lock_guard<std::mutex> g(mu_);
            const std::string current = [&] {
                for (const auto& entry : e_) {
                    if ((path_ == "/" ? path_ + entry->name : path_ + "/" + entry->name) != identity)
                        continue;
                    if (!entry->stat_ok || !entry->stated.load(std::memory_order_acquire)) return std::string{};
                    return std::to_string(entry->device) + ":" + std::to_string(entry->inode) + ":" +
                           std::to_string(static_cast<int64_t>(entry->size)) + ":" +
                           std::to_string(entry->mtime_ns) + ":" + std::to_string(entry->ctime_ns);
                }
                return std::string{};
            }();
            // A preview may finish after a rescan has replaced this row. Never attach those pixels
            // to a new file that happens to have the same path.
            if (current.empty() || current != version) return;
            thumbnails_[identity] = CachedThumbnail{version, std::move(thumbnail)};
            thumbnail_order_.erase(std::remove(thumbnail_order_.begin(), thumbnail_order_.end(),
                                                identity), thumbnail_order_.end());
            thumbnail_order_.push_back(identity);
            while (thumbnail_order_.size() > 48) {
                thumbnails_.erase(thumbnail_order_.front());
                thumbnail_order_.pop_front();
            }
            changed = on_change_;
        }
        if (changed) changed();
    }

private:
    mutable std::mutex mu_;
    std::vector<std::unique_ptr<Entry>> e_;
    std::string path_;
    DirectoryMediaCounts media_counts_;
    std::string filter_;
    std::vector<int> view_;        // row -> entry, when a filter is on
    std::function<void()> on_change_;
    std::map<std::string, CachedThumbnail> thumbnails_;
    std::deque<std::string> thumbnail_order_;
    int want_first_ = 0, want_last_ = 0, generation_ = 0, stated_ = 0;
    int sort_col_ = 0;
    bool sort_asc_ = true;
    bool show_hidden_ = false;
    bool manual_ = false;
    std::unordered_map<std::string, size_t> manual_order_;

    // The filter is a VIEW over the entries, so it has to be rebuilt whenever their order
    // changes -- a sort that left view_ pointing at the old positions would show the right rows
    // in the wrong places, which looks like corruption rather than like a sort.
    void rebuild_view_locked() {
        view_.clear();
        // The view is on whenever EITHER a text filter or the hidden rule excludes something,
        // so the two cannot disagree about which rows exist.
        if (filter_.empty() && show_hidden_) return;
        for (size_t i = 0; i < e_.size(); i++) {
            if (!show_hidden_ && e_[i]->hidden) continue;
            if (!filter_.empty() && !strcasestr(e_[i]->name.c_str(), filter_.c_str())) continue;
            view_.push_back((int)i);
        }
    }

    void sort_locked(std::vector<std::unique_ptr<Entry>>& v) {
        const int col = sort_col_;
        const bool asc = sort_asc_;
        const bool manual = manual_;
        const auto manual_order = manual_order_;
        const std::string path = path_;
        std::sort(v.begin(), v.end(),
                  [col, asc, manual, manual_order, path](const std::unique_ptr<Entry>& a, const std::unique_ptr<Entry>& b) {
                      if (a->dir != b->dir) return a->dir > b->dir;
                      if (manual) {
                          const auto full = [&path](const Entry& e) { return path == "/" ? path + e.name : path + "/" + e.name; };
                          const auto ai = manual_order.find(full(*a)), bi = manual_order.find(full(*b));
                          const size_t av = ai == manual_order.end() ? SIZE_MAX : ai->second;
                          const size_t bv = bi == manual_order.end() ? SIZE_MAX : bi->second;
                          if (av != bv) return av < bv;
                          return strcasecmp(a->name.c_str(), b->name.c_str()) < 0;
                      }
                      int c = 0;
                      if (col == 1) {
                          // A row whose lstat has not landed sorts as zero rather than jumping
                          // once it does. It will be re-sorted; see the worker.
                          const off_t x = a->stated.load(std::memory_order_acquire) ? a->size : 0;
                          const off_t y = b->stated.load(std::memory_order_acquire) ? b->size : 0;
                          c = x < y ? -1 : (x > y ? 1 : 0);
                      } else if (col == 2) {
                          const time_t x = a->stated.load(std::memory_order_acquire) ? a->mtime : 0;
                          const time_t y = b->stated.load(std::memory_order_acquire) ? b->mtime : 0;
                          c = x < y ? -1 : (x > y ? 1 : 0);
                      } else if (col == 3) {
                          // Type is a presentation sort, derived from the suffix and never
                          // decoded from file contents. Hidden files such as .bashrc have no
                          // suffix; a trailing dot is likewise treated as an empty type.
                          auto suffix = [](const std::string& name) -> const char* {
                              const size_t dot = name.find_last_of('.');
                              if (dot == std::string::npos || dot == 0 || dot + 1 >= name.size())
                                  return "";
                              return name.c_str() + dot + 1;
                          };
                          c = strcasecmp(suffix(a->name), suffix(b->name));
                      }
                      // Name is the column-0 order AND the tie-break for the others, so two
                      // files of the same size do not shuffle between frames.
                      if (c == 0) c = strcasecmp(a->name.c_str(), b->name.c_str());
                      return asc ? c < 0 : c > 0;
                  });
    }
    std::atomic<bool> stop_{false};
    std::thread worker_;
};

// ---- the sidebar's source ---------------------------------------------------------------------
//
// Directories only, read on demand and cached by path. Three things about it are deliberate:
//
// Expandable is true for EVERY directory, because answering it honestly means reading the
// directory to see whether it holds another one -- which is the work that expanding does. So a
// chevron may open onto nothing. That is the trade every file manager makes, and the alternative
// (reading one level ahead of what the user asked for) costs a readdir per visible row.
//
// Directory-ness comes from the dirent's d_type, not from a stat. On a filesystem that answers
// DT_UNKNOWN we fall back to a stat for that entry alone; the point is that the common case does
// not pay for it. This is the same lesson DirRows measured: readdir on 3-5k entries is 0.9-1.8 ms
// and the lstats are 13-43 ms.
//
// Expands are asynchronous: Children returns false on a cache miss, and the TreeSource contract
// draws that row as pending until the worker calls on_change_. A network mount therefore never
// stalls the event loop or a frame.
class PlacesTree : public aurora::ui::TreeSource {
    struct DeviceMount {
        std::string path;
        std::string name;
        std::string source;
        std::string filesystem;
        std::string trash_files;
        dev_t device = 0;
        ino_t inode = 0;
        bool operator==(const DeviceMount&) const = default;
    };

    struct ReadRequest {
        std::string id;
        uint64_t epoch = 0;
        uint64_t ticket = 0;
    };

    struct State {
        std::mutex mu;
        std::condition_variable ready;
        std::condition_variable device_ready;
        std::map<std::string, std::vector<aurora::ui::TreeItem>> cache;
        std::map<std::string, uint64_t> pending;
        std::deque<ReadRequest> queue;
        uint64_t cache_epoch = 0;
        uint64_t next_read_ticket = 0;
        std::function<void()> on_change;
        std::vector<DeviceMount> device_snapshot;
        bool device_snapshot_ready = false;
        bool stopping = false;
        bool callback_stopped = false;
        bool worker_finished = false;
        bool device_worker_finished = false;
        std::mutex callback_mu;
    };

public:
    explicit PlacesTree(const std::string& home, std::string trash,
                        std::vector<std::string> bookmarks = {})
        : home_(home), trash_(std::move(trash)), bookmarks_(std::move(bookmarks)),
          state_(std::make_shared<State>()) {
        worker_ = std::thread([state = state_] {
            work(state);
            {
                std::lock_guard<std::mutex> lock(state->mu);
                state->worker_finished = true;
            }
            state->ready.notify_all();
        });
        try {
            device_worker_ = std::thread([state = state_] {
                watch_devices(state);
                {
                    std::lock_guard<std::mutex> lock(state->mu);
                    state->device_worker_finished = true;
                }
                state->device_ready.notify_all();
            });
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(state_->mu);
                state_->stopping = true;
            }
            state_->ready.notify_all();
            if (worker_.joinable()) worker_.join();
            throw;
        }
    }
    ~PlacesTree() override { Stop(); }

    bool Children(const std::string& id, std::vector<aurora::ui::TreeItem>* out) override {
        if (id.empty()) {
            auto section = [&](const char* key, const char* title) {
                out->push_back(aurora::ui::TreeItem{key, title, false, true, false, true, {}});
            };
            auto place = [&](const std::string& path, const std::string& title) {
                // Root places are labels over paths, not a promise that a mount is presently
                // online. Never probe a network home or bookmark from Draw; navigation itself
                // is asynchronous and reports an unavailable destination in the status line.
                if (!path.empty())
                    out->push_back(aurora::ui::TreeItem{path, title, false, false, true, true, {}});
            };
            // Places are flat destinations; the filesystem is a separate expandable tree.
            section("__atlas_places", "Places");
            place(home_, "Home");
            place("/tmp", "Temporary");
            place(trash_, "Trash");
            for (const std::string& bookmark : bookmarks_) {
                const size_t slash = bookmark.find_last_of('/');
                const std::string label = bookmark.substr(slash == std::string::npos ? 0 : slash + 1);
                place(bookmark, label.empty() ? bookmark : label);
            }
            section("__atlas_devices", "Devices");
            std::vector<DeviceMount> devices;
            bool devices_ready = false;
            {
                std::lock_guard<std::mutex> lock(state_->mu);
                devices = state_->device_snapshot;
                devices_ready = state_->device_snapshot_ready;
            }
            devices_ = devices;
            if (!devices_ready) {
                out->push_back(aurora::ui::TreeItem{"__atlas_devices_pending", "Checking mounted volumes…",
                                                    false, false, true, false, {}});
            } else if (devices.empty()) {
                out->push_back(aurora::ui::TreeItem{"__atlas_no_devices", "No mounted volumes",
                                                    false, false, true, false, {}});
            } else for (const auto& device : devices) {
                out->push_back(aurora::ui::TreeItem{
                    device.path, device.name, false, false, true, true, {}});
                if (!device.trash_files.empty())
                    out->push_back(aurora::ui::TreeItem{
                        device.trash_files, "Trash · " + device.name, false, false, true, true, {}});
            }
            section("__atlas_filesystem", "Filesystem");
            out->push_back(aurora::ui::TreeItem{"/", "Browse filesystem", true, false, false, true, {}});
            return true;
        }
        std::lock_guard<std::mutex> lock(state_->mu);
        const auto it = state_->cache.find(id);
        if (it != state_->cache.end()) { *out = it->second; return true; }
        if (!state_->stopping && !state_->pending.count(id)) {
            const uint64_t epoch = state_->cache_epoch;
            const uint64_t ticket = ++state_->next_read_ticket;
            state_->pending.emplace(id, ticket);
            state_->queue.push_back(ReadRequest{id, epoch, ticket});
            state_->ready.notify_one();
        }
        return false;
    }

    std::string Parent(const std::string& id) const override {
        // A root place has no parent IN THIS TREE even though its path has one: revealing
        // ~/Documents must open Home, not walk up to / and open the whole chain under
        // Filesystem, which would be a second, duplicate route to the same directory.
        if (is_place(id) || id == "/" || id.empty()) return std::string();
        if (id == home_ + "/") return std::string();
        const size_t slash = id.find_last_of('/');
        if (slash == std::string::npos) return std::string();
        return slash == 0 ? std::string("/") : id.substr(0, slash);
    }

    // Path resolution and stat can block on removable or remote filesystems. Call this from a
    // worker when the path did not come from a row model that already knows it is a directory.
    static std::string ResolveBookmark(const std::string& path) {
        char resolved[PATH_MAX];
        if (!realpath(path.c_str(), resolved)) return {};
        struct stat st{};
        if (stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode)) return {};
        return resolved;
    }

    // UI-thread-only commit after ResolveBookmark has run off-thread. Bookmarks affect navigation
    // only; if the directory disappears between validation and this commit, the ordinary async
    // navigation path reports it without blocking a frame.
    bool AddBookmarkResolved(const std::string& resolved) {
        // Filesystem root already has its own expandable entry below Places; adding it here would
        // create a duplicate destination with a blank leaf label.
        if (resolved.empty() || resolved == "/" || resolved.front() != '/' || is_place(resolved))
            return false;
        bookmarks_.push_back(resolved);
        ForgetAll();
        changed();
        return true;
    }

    bool AddBookmark(const std::string& path) {
        return AddBookmarkResolved(ResolveBookmark(path));
    }

    bool RemoveBookmark(const std::string& path) {
        const auto it = std::find(bookmarks_.begin(), bookmarks_.end(), path);
        if (it == bookmarks_.end()) return false;
        bookmarks_.erase(it);
        ForgetAll();
        changed();
        return true;
    }

    bool IsBookmark(const std::string& path) const {
        return std::find(bookmarks_.begin(), bookmarks_.end(), path) != bookmarks_.end();
    }

    bool IsPlace(const std::string& path) const {
        return path == home_ || path == "/tmp" || path == trash_ || IsTrashPath(path) || IsBookmark(path) ||
               std::any_of(devices_.begin(), devices_.end(), [&](const auto& d) { return d.path == path; });
    }

    std::vector<std::string> Bookmarks() const { return bookmarks_; }

    void SetBookmarks(std::vector<std::string> bookmarks) {
        bookmarks_ = std::move(bookmarks);
        ForgetAll();
        changed();
    }

    // A directory whose contents changed on disk, or one we want re-read after a rename.
    void Forget(const std::string& id) {
        std::lock_guard<std::mutex> lock(state_->mu);
        state_->cache.erase(id);
        state_->pending.erase(id);
        state_->queue.erase(std::remove_if(state_->queue.begin(), state_->queue.end(),
            [&](const ReadRequest& request) { return request.id == id; }), state_->queue.end());
    }

    void ForgetAll() {
        std::lock_guard<std::mutex> lock(state_->mu);
        ++state_->cache_epoch;
        state_->cache.clear();
        state_->pending.clear();
        state_->queue.clear();
    }

    void SetOnChange(std::function<void()> callback) {
        std::lock_guard<std::mutex> lock(state_->mu);
        state_->on_change = std::move(callback);
    }

    std::function<bool()> ActiveChecker() const {
        std::weak_ptr<State> weak = state_;
        return [weak] {
            const auto state = weak.lock();
            if (!state) return false;
            std::lock_guard<std::mutex> lock(state->mu);
            return !state->stopping;
        };
    }

    void Stop() {
        {
            std::lock_guard<std::mutex> callback_lock(state_->callback_mu);
            state_->callback_stopped = true;
        }
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            state_->stopping = true;
        }
        state_->ready.notify_all();
        state_->device_ready.notify_all();
        auto stop_worker = [&](std::thread& worker, bool tree) {
            if (!worker.joinable()) return;
            bool finished = false;
            if (worker.get_id() != std::this_thread::get_id()) {
                std::unique_lock<std::mutex> lock(state_->mu);
                auto& completion = tree ? state_->ready : state_->device_ready;
                finished = completion.wait_for(lock, timing::kDirectoryWorkerStopWait, [&] {
                    return tree ? state_->worker_finished : state_->device_worker_finished;
                });
            }
            if (finished) worker.join();
            else worker.detach();
        };
        stop_worker(worker_, true);
        stop_worker(device_worker_, false);
    }

private:
    static bool IsTrashPath(const std::string& path) {
        const size_t files = path.rfind("/files");
        if (files == std::string::npos || files + 6 != path.size()) return false;
        const size_t base = path.rfind('/', files - 1);
        if (base == std::string::npos) return false;
        const std::string root = path.substr(0, base);
        const size_t slash = root.find_last_of('/');
        const std::string name = root.substr(slash == std::string::npos ? 0 : slash + 1);
        if (name == "Trash" || name == ".Trash" || name.rfind(".Trash-", 0) == 0) return true;
        if (name.empty() || !std::all_of(name.begin(), name.end(),
                [](unsigned char c) { return std::isdigit(c); })) return false;
        const std::string parent = slash == std::string::npos ? "" : root.substr(0, slash);
        const size_t parent_slash = parent.find_last_of('/');
        return parent.substr(parent_slash == std::string::npos ? 0 : parent_slash + 1) == ".Trash";
    }
    static void notify_changed(const std::shared_ptr<State>& state) {
        std::lock_guard<std::mutex> callback_lock(state->callback_mu);
        if (state->callback_stopped) return;
        std::function<void()> callback;
        {
            std::lock_guard<std::mutex> lock(state->mu);
            callback = state->on_change;
        }
        if (callback) callback();
    }
    void changed() { notify_changed(state_); }
    bool is_place(const std::string& path) const { return IsPlace(path); }
    static std::vector<DeviceMount> detected_devices() {
        std::vector<DeviceMount> result;
        FILE* f = setmntent("/proc/self/mounts", "r");
        if (!f) return result;
        while (struct mntent* m = getmntent(f)) {
            const std::string dir = m->mnt_dir ? m->mnt_dir : "";
            if (dir.rfind("/run/media/", 0) != 0 && dir.rfind("/media/", 0) != 0 && dir.rfind("/mnt/", 0) != 0)
                continue;
            struct stat st;
            if (stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            const size_t slash = dir.find_last_of('/');
            std::string name = dir.substr(slash == std::string::npos ? 0 : slash + 1);
            if (name.empty()) name = dir;
            result.push_back(DeviceMount{dir, name,
                                         m->mnt_fsname ? m->mnt_fsname : "",
                                         m->mnt_type ? m->mnt_type : "",
                                         {}, st.st_dev, st.st_ino});
        }
        endmntent(f);
        std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
            return a.path < b.path;
        });
        result.erase(std::unique(result.begin(), result.end(), [](const auto& a, const auto& b) {
            return a.path == b.path;
        }), result.end());
        const std::string uid = std::to_string(getuid());
        for (auto& device : result) {
            for (const std::string& local_root : {
                     device.path + "/.Trash/" + uid,
                     device.path + "/.Trash-" + uid}) {
                struct stat st {};
                const std::string files = local_root + "/files";
                const std::string info = local_root + "/info";
                if (stat(files.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
                    stat(info.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                    device.trash_files = files;
                    break;
                }
            }
        }
        return result;
    }
    static void work(const std::shared_ptr<State>& state) {
        for (;;) {
            ReadRequest request;
            {
                std::unique_lock<std::mutex> lock(state->mu);
                state->ready.wait(lock, [&] { return state->stopping || !state->queue.empty(); });
                if (state->stopping) return;
                request = std::move(state->queue.front());
                state->queue.pop_front();
            }
            std::vector<aurora::ui::TreeItem> children = read(request.id);
            {
                std::lock_guard<std::mutex> lock(state->mu);
                const auto pending = state->pending.find(request.id);
                const bool current_request = pending != state->pending.end() &&
                                             pending->second == request.ticket;
                if (current_request)
                    state->pending.erase(pending);
                if (state->stopping) return;
                if (request.epoch != state->cache_epoch || !current_request) continue;
                state->cache[request.id] = std::move(children);
            }
            notify_changed(state);
        }
    }

    static void watch_devices(const std::shared_ptr<State>& state) {
        auto previous = detected_devices();
        {
            std::lock_guard<std::mutex> lock(state->mu);
            state->device_snapshot = previous;
            state->device_snapshot_ready = true;
        }
        notify_changed(state);
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(state->mu);
                if (state->device_ready.wait_for(lock, timing::kPlacesWorkerWait,
                                                 [&] { return state->stopping; }))
                    return;
            }
            auto current = detected_devices();
            if (current == previous) continue;
            previous = std::move(current);
            {
                std::lock_guard<std::mutex> lock(state->mu);
                if (state->stopping) return;
                // A mount can be replaced at the same path. Invalidate cached children and
                // queued reads together; an already-running read carries the old epoch and
                // cannot repopulate the cache when it eventually returns.
                ++state->cache_epoch;
                state->cache.clear();
                state->pending.clear();
                state->queue.clear();
                state->device_snapshot = previous;
                state->device_snapshot_ready = true;
            }
            // The source callback schedules TreeInvalidate on the window loop. That rebuild asks
            // Children("") again, which copies the snapshot on the UI thread; this worker never
            // races IsPlace()/Parent() reads of devices_.
            notify_changed(state);
        }
    }

    static std::vector<aurora::ui::TreeItem> read(const std::string& dir) {
        constexpr size_t kMaxSidebarFolders = 2000;
        std::vector<aurora::ui::TreeItem> kids;
        std::map<std::string, std::string> selected;
        size_t directory_count = 0;
        DIR* d = opendir(dir.c_str());
        if (!d) {
            const int error = errno;
            kids.push_back(aurora::ui::TreeItem{
                "__atlas_tree_error__:" + dir, "Cannot read folder", false, false, true, false,
                strerror(error)});
            return kids;
        }
        const std::string base = dir == "/" ? std::string() : dir;
        int read_error = 0;
        for (;;) {
            errno = 0;
            const struct dirent* ent = readdir(d);
            if (!ent) {
                read_error = errno;
                break;
            }
            if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
            if (ent->d_name[0] == '.') continue;          // dotfiles stay out of the sidebar
            bool is_dir = ent->d_type == DT_DIR;
            if (ent->d_type == DT_UNKNOWN) {
                struct stat st;
                is_dir = lstat((base + "/" + ent->d_name).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
            }
            if (!is_dir) continue;
            ++directory_count;
            std::string key(ent->d_name);
            std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            key.push_back('\0');
            key.append(ent->d_name); // stable tie-break for names that differ only by case
            selected.emplace(std::move(key), ent->d_name);
            if (selected.size() > kMaxSidebarFolders) {
                auto last = selected.end();
                --last;
                selected.erase(last);
            }
        }
        closedir(d);
        kids.reserve(selected.size() + (directory_count > kMaxSidebarFolders ? 1 : 0) +
                     (read_error != 0 ? 1 : 0));
        for (const auto& [key, label] : selected) {
            (void)key;
            kids.push_back(aurora::ui::TreeItem{base + "/" + label, label,
                                                 true, false, false, true, {}});
        }
        if (directory_count > kMaxSidebarFolders) {
            kids.push_back(aurora::ui::TreeItem{
                "__atlas_more_folders__:" + dir, "More folders not shown",
                false, false, false, false,
                "Browse this directory in the main file list"});
        }
        if (read_error != 0) {
            kids.push_back(aurora::ui::TreeItem{
                "__atlas_tree_error__:" + dir, "Folder listing incomplete", false, false, true,
                false, strerror(read_error)});
        }
        return kids;
    }

    std::string home_;
    std::string trash_;
    std::vector<std::string> bookmarks_;
    std::vector<DeviceMount> devices_;
    std::shared_ptr<State> state_;
    std::thread worker_;
    std::thread device_worker_;
};


}  // namespace browse
}  // namespace ui
}  // namespace aurora

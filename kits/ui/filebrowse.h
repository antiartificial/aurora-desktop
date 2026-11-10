// The file-browsing model Atlas and the capability chooser share: DirRows (a directory as Rows, a names scan followed by demand-driven
// metadata on a worker) and PlacesTree (the sidebar's TreeSource). Moved out of
// demo/atlas.cpp unchanged; the comments on both classes record measurements and bugs and travel with them.
// Header-only because the two binaries that use it are the only callers.
#pragma once

#include "ui.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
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
    int error = 0;
    double elapsed_ms = 0;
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
        entry->hidden = de->d_name[0] == '.';
        result.entries.push_back(std::move(entry));
    }
    result.elapsed_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
    return result;
}

// One scan can run and one request can wait. A new request replaces the waiting one and
// cancels the running scan between filesystem calls. A result posted just before cancellation
// can still be queued for the UI, so the consumer checks IsCurrent again before committing it.
class DirectoryReader {
public:
    using Ready = std::function<void(uint64_t, DirectoryScan)>;

    explicit DirectoryReader(Ready ready)
        : ready_(std::move(ready)), worker_([this] { Run(); }) {}
    ~DirectoryReader() { Stop(); }

    void Request(std::string path) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            pending_ = RequestData{++generation_, std::move(path)};
        }
        wake_.notify_one();
    }

    bool IsCurrent(uint64_t generation) const { return generation == generation_.load(); }

    void Stop() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stopping_ = true;
            ++generation_;
        }
        wake_.notify_one();
        if (worker_.joinable()) worker_.join();
    }

private:
    struct RequestData {
        uint64_t generation;
        std::string path;
    };

    void Run() {
        for (;;) {
            std::unique_lock<std::mutex> lock(mu_);
            wake_.wait(lock, [this] { return stopping_ || pending_.has_value(); });
            if (stopping_) return;
            RequestData request = std::move(*pending_);
            pending_.reset();
            lock.unlock();

            if (!IsCurrent(request.generation)) continue;
            auto result = ScanDirectory(request.path, [&] { return !IsCurrent(request.generation); });
            if (IsCurrent(request.generation)) ready_(request.generation, std::move(result));
        }
    }

    Ready ready_;
    std::mutex mu_;
    std::condition_variable wake_;
    std::optional<RequestData> pending_;
    std::atomic<uint64_t> generation_{0};
    bool stopping_ = false;
    std::thread worker_;
};

class DirRows : public Rows {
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
        e_ = std::move(result.entries);
        path_ = std::move(result.path);
        sort_locked(e_);
        rebuild_view_locked();
    }

    // The filter is a view over what readdir already gave us, not a re-read. The names are in
    // memory, so narrowing is a scan; re-running readdir per keystroke would be slower and also
    // wrong, because the directory can change between keystrokes and the list would jump.
    void SetFilter(const std::string& f) {
        std::lock_guard<std::mutex> g(mu_);
        filter_ = f;
        rebuild_view_locked();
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
                        if (okst) { e_[i]->size = st.st_size; e_[i]->mtime = st.st_mtime; }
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
        return i < 0 ? std::string() : e_[i]->name;
    }
    int RowForIdentity(const std::string& identity) const {
        std::lock_guard<std::mutex> g(mu_);
        if (identity.empty()) return -1;
        for (int row = 0; row < (filter_.empty() && show_hidden_ ? (int)e_.size() : (int)view_.size()); ++row) {
            const int i = map(row);
            if (i >= 0 && e_[i]->name == identity) return row;
        }
        return -1;
    }

private:
    mutable std::mutex mu_;
    std::vector<std::unique_ptr<Entry>> e_;
    std::string path_;
    std::string filter_;
    std::vector<int> view_;        // row -> entry, when a filter is on
    std::function<void()> on_change_;
    int want_first_ = 0, want_last_ = 0, generation_ = 0, stated_ = 0;
    int sort_col_ = 0;
    bool sort_asc_ = true;
    bool show_hidden_ = false;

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
        std::sort(v.begin(), v.end(),
                  [col, asc](const std::unique_ptr<Entry>& a, const std::unique_ptr<Entry>& b) {
                      if (a->dir != b->dir) return a->dir > b->dir;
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
public:
    explicit PlacesTree(const std::string& home) : home_(home), worker_([this] { work(); }) {}
    ~PlacesTree() override { Stop(); }

    bool Children(const std::string& id, std::vector<aurora::ui::TreeItem>* out) override {
        if (id.empty()) {
            // The roots are PLACES, not the filesystem: a sidebar that starts at / makes the
            // user walk down to where they live every time.
            out->push_back(aurora::ui::TreeItem{home_, "Home", true});
            out->push_back(aurora::ui::TreeItem{"/tmp", "Temporary", true});
            out->push_back(aurora::ui::TreeItem{"/", "Filesystem", true});
            return true;
        }
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = cache_.find(id);
        if (it != cache_.end()) { *out = it->second; return true; }
        if (!stopping_ && pending_.insert(id).second) {
            queue_.push_back(id);
            ready_.notify_one();
        }
        return false;
    }

    std::string Parent(const std::string& id) const override {
        // A root place has no parent IN THIS TREE even though its path has one: revealing
        // ~/Documents must open Home, not walk up to / and open the whole chain under
        // Filesystem, which would be a second, duplicate route to the same directory.
        if (id == home_ || id == "/tmp" || id == "/" || id.empty()) return std::string();
        if (id == home_ + "/") return std::string();
        const size_t slash = id.find_last_of('/');
        if (slash == std::string::npos) return std::string();
        return slash == 0 ? std::string("/") : id.substr(0, slash);
    }

    // A directory whose contents changed on disk, or one we want re-read after a rename.
    void Forget(const std::string& id) {
        std::lock_guard<std::mutex> lock(mu_);
        cache_.erase(id);
    }

    void SetOnChange(std::function<void()> callback) {
        std::lock_guard<std::mutex> lock(mu_);
        on_change_ = std::move(callback);
    }

    void Stop() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (stopping_) return;
            stopping_ = true;
            ready_.notify_all();
        }
        if (worker_.joinable()) worker_.join();
    }

private:
    void work() {
        for (;;) {
            std::string id;
            {
                std::unique_lock<std::mutex> lock(mu_);
                ready_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
                if (stopping_) return;
                id = std::move(queue_.front());
                queue_.pop_front();
            }
            std::vector<aurora::ui::TreeItem> children = read(id);
            std::function<void()> changed;
            {
                std::lock_guard<std::mutex> lock(mu_);
                pending_.erase(id);
                if (stopping_) return;
                cache_[id] = std::move(children);
                changed = on_change_;
            }
            if (changed) changed();
        }
    }

    std::vector<aurora::ui::TreeItem> read(const std::string& dir) const {
        std::vector<aurora::ui::TreeItem> kids;
        DIR* d = opendir(dir.c_str());
        if (!d) return kids;
        const std::string base = dir == "/" ? std::string() : dir;
        while (const struct dirent* ent = readdir(d)) {
            if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
            if (ent->d_name[0] == '.') continue;          // dotfiles stay out of the sidebar
            bool is_dir = ent->d_type == DT_DIR;
            if (ent->d_type == DT_UNKNOWN) {
                struct stat st;
                is_dir = lstat((base + "/" + ent->d_name).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
            }
            if (!is_dir) continue;
            kids.push_back(
                aurora::ui::TreeItem{base + "/" + ent->d_name, ent->d_name, true});
            if (kids.size() >= 2000) break;    // a sidebar is not a place to render 50,000 rows
        }
        closedir(d);
        std::sort(kids.begin(), kids.end(),
                  [](const aurora::ui::TreeItem& a, const aurora::ui::TreeItem& b) {
                      return strcasecmp(a.label.c_str(), b.label.c_str()) < 0;
                  });
        return kids;
    }

    std::string home_;
    mutable std::mutex mu_;
    std::condition_variable ready_;
    std::map<std::string, std::vector<aurora::ui::TreeItem>> cache_;
    std::set<std::string> pending_;
    std::deque<std::string> queue_;
    std::function<void()> on_change_;
    bool stopping_ = false;
    std::thread worker_;
};


}  // namespace browse
}  // namespace ui
}  // namespace aurora

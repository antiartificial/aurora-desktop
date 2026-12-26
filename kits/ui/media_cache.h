#pragma once

#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace aurora::ui::media_cache {

struct Image {
    int width = 0;
    int height = 0;
    std::vector<uint32_t> argb;
    uint64_t id = 0;
};

inline uint64_t Hash(const std::string& value) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : value) { h ^= c; h *= 1099511628211ull; }
    return h;
}

inline std::string Key(const std::string& cache_class, const std::string& identity,
                       const std::string& version, int max_edge) {
    return cache_class + "\n" + std::to_string(max_edge) + "\n" + identity + "\n" + version;
}

inline int OpenDirectory(const std::string& path, bool create = true) {
    if (path.empty()) return -1;
    // Walk from a pinned root one component at a time. O_NOFOLLOW on only the final path would
    // still allow ~/.cache/aurora to be redirected through a symlink in an earlier component.
    int current = open(path.front() == '/' ? "/" : ".",
                       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (current < 0) return -1;
    size_t at = path.front() == '/' ? 1 : 0;
    while (at < path.size()) {
        while (at < path.size() && path[at] == '/') ++at;
        if (at == path.size()) break;
        const size_t end = path.find('/', at);
        const size_t stop = end == std::string::npos ? path.size() : end;
        const std::string component = path.substr(at, stop - at);
        at = stop;
        if (component == ".") continue;
        if (component == ".." || component.empty()) { close(current); return -1; }
        int next = openat(current, component.c_str(),
                          O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0 && errno == ENOENT && create) {
            if (mkdirat(current, component.c_str(), 0700) != 0 && errno != EEXIST) {
                close(current);
                return -1;
            }
            next = openat(current, component.c_str(),
                          O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        }
        if (next < 0) { close(current); return -1; }
        close(current);
        current = next;
    }
    struct stat st{};
    if (fstat(current, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
        ((st.st_mode & 0777) != 0700 && fchmod(current, 0700) != 0)) {
        close(current);
        return -1;
    }
    return current;
}

inline bool Directory(const std::string& path) {
    const int fd = OpenDirectory(path);
    if (fd < 0) return false;
    close(fd);
    return true;
}

inline std::shared_ptr<Image> Read(const std::string& cache_dir, const std::string& key,
                                   int max_edge) {
    if (max_edge < 1 || max_edge > 256) return {};
    char name[32];
    std::snprintf(name, sizeof name, "%016llx.rgba", (unsigned long long)Hash(key));
    const int cache_fd = OpenDirectory(cache_dir, false);
    if (cache_fd < 0) return {};
    int fd = openat(cache_fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    close(cache_fd);
    if (fd < 0) return {};
    struct stat st{};
    const size_t max_bytes = sizeof(uint32_t) + key.size() + 2 * sizeof(uint32_t) +
                             (size_t)max_edge * max_edge * sizeof(uint32_t);
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        st.st_size < (off_t)(2 * sizeof(uint32_t)) || st.st_size > (off_t)max_bytes) {
        close(fd);
        return {};
    }
    uint32_t key_size = 0;
    size_t key_size_offset = 0;
    while (key_size_offset < sizeof key_size) {
        const ssize_t n = read(fd, reinterpret_cast<uint8_t*>(&key_size) + key_size_offset,
                               sizeof key_size - key_size_offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); return {}; }
        key_size_offset += (size_t)n;
    }
    // The cache file is user-owned and may be truncated or corrupt. Validate its length before
    // using it for an allocation; otherwise a four-byte bogus header can request gigabytes here.
    if (key_size != key.size()) { close(fd); return {}; }
    std::string saved_key(key.size(), '\0');
    size_t key_offset = 0;
    while (key_offset < saved_key.size()) {
        const ssize_t n = read(fd, saved_key.data() + key_offset, saved_key.size() - key_offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); return {}; }
        key_offset += (size_t)n;
    }
    uint32_t dims[2]{};
    size_t dims_offset = 0;
    while (dims_offset < sizeof dims) {
        const ssize_t n = read(fd, reinterpret_cast<uint8_t*>(dims) + dims_offset,
                               sizeof dims - dims_offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); return {}; }
        dims_offset += (size_t)n;
    }
    if (saved_key != key || !dims[0] || !dims[1] || dims[0] > (uint32_t)max_edge ||
        dims[1] > (uint32_t)max_edge) { close(fd); return {}; }
    const size_t pixels = (size_t)dims[0] * dims[1];
    if ((size_t)st.st_size != sizeof key_size + key.size() + sizeof dims +
                                  pixels * sizeof(uint32_t)) { close(fd); return {}; }
    auto out = std::make_shared<Image>();
    out->width = (int)dims[0];
    out->height = (int)dims[1];
    out->argb.resize(pixels);
    size_t off = 0, bytes = pixels * sizeof(uint32_t);
    while (off < bytes) {
        const ssize_t n = read(fd, reinterpret_cast<uint8_t*>(out->argb.data()) + off, bytes - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); return {}; }
        off += (size_t)n;
    }
    uint8_t extra;
    const ssize_t trailing = read(fd, &extra, 1);
    close(fd);
    if (trailing != 0) return {};
    out->id = Hash(key);
    return out;
}

inline void Write(const std::string& cache_dir, const std::string& key, const Image& image,
                  int max_edge, size_t max_entries = 256) {
    if (max_edge < 1 || max_edge > 256 || image.width < 1 || image.height < 1 ||
        image.width > max_edge || image.height > max_edge ||
        image.argb.size() != (size_t)image.width * image.height) return;
    // Several visible thumbnails may finish decoding together. Keep publication plus eviction
    // atomic with respect to other writers in this process, otherwise two scans can each miss
    // the other's just-published entry and leave the cache above its configured cap.
    static std::mutex write_mutex;
    std::lock_guard<std::mutex> write_guard(write_mutex);
    char name[32];
    std::snprintf(name, sizeof name, "%016llx.rgba", (unsigned long long)Hash(key));
    static std::atomic<uint64_t> sequence{0};
    const int cache_fd = OpenDirectory(cache_dir);
    if (cache_fd < 0) return;
    const std::string tmp = std::string(name) + ".tmp." +
                            std::to_string((unsigned long long)getpid()) + "." +
                            std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
    int fd = openat(cache_fd, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) { close(cache_fd); return; }
    const uint32_t dims[2] = {(uint32_t)image.width, (uint32_t)image.height};
    auto write_all = [fd](const void* data, size_t bytes) {
        const auto* p = static_cast<const uint8_t*>(data);
        while (bytes) {
            const ssize_t n = write(fd, p, bytes);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            p += n; bytes -= (size_t)n;
        }
        return true;
    };
    const uint32_t key_size = (uint32_t)key.size();
    const bool ok = key.size() <= UINT32_MAX && write_all(&key_size, sizeof key_size) &&
                    write_all(key.data(), key.size()) && write_all(dims, sizeof dims) &&
                    write_all(image.argb.data(), image.argb.size() * sizeof(uint32_t)) &&
                    fsync(fd) == 0;
    close(fd);
    if (!ok || renameat(cache_fd, tmp.c_str(), cache_fd, name) != 0) {
        unlinkat(cache_fd, tmp.c_str(), 0);
        close(cache_fd);
        return;
    }
    timeval now{};
    gettimeofday(&now, nullptr);
    const timespec touched[2] = {{now.tv_sec, now.tv_usec * 1000},
                                 {now.tv_sec, now.tv_usec * 1000}};
    (void)utimensat(cache_fd, name, touched, AT_SYMLINK_NOFOLLOW);

    DIR* dir = fdopendir(dup(cache_fd));
    if (!dir) { close(cache_fd); return; }
    struct Entry { std::string name; timespec mtime; };
    std::vector<Entry> entries;
    const size_t entry_limit = std::min(max_entries, size_t{256});
    const auto newer = [](const Entry& a, const Entry& b) {
        if (a.mtime.tv_sec != b.mtime.tv_sec) return a.mtime.tv_sec > b.mtime.tv_sec;
        if (a.mtime.tv_nsec != b.mtime.tv_nsec) return a.mtime.tv_nsec > b.mtime.tv_nsec;
        return a.name > b.name;
    };
    while (dirent* e = readdir(dir)) {
        const std::string candidate = e->d_name;
        if (candidate.size() != 21 || candidate.substr(16) != ".rgba") continue;
        struct stat st{};
        if (fstatat(dirfd(dir), candidate.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISREG(st.st_mode) && st.st_uid == geteuid()) {
            Entry entry{candidate, st.st_mtim};
            const auto position = std::lower_bound(entries.begin(), entries.end(), entry, newer);
            entries.insert(position, std::move(entry));
            if (entries.size() > entry_limit) {
                const std::string stale = std::move(entries.back().name);
                entries.pop_back();
                (void)unlinkat(cache_fd, stale.c_str(), 0);
            }
        }
    }
    closedir(dir);
    close(cache_fd);
}

}  // namespace aurora::ui::media_cache

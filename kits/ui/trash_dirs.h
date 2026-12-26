#pragma once

#include <filesystem>
#include <string>

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace aurora::ui::trash_dirs {

// Recognize the directory that contains the recoverable entries. This covers the XDG user Trash,
// mount-local `.Trash-<uid>`, and shared `.Trash/<uid>` layouts without mistaking a parent named
// `files` for a Trash directory.
inline bool IsFilesPath(const std::string& path) {
    constexpr char suffix[] = "/files";
    constexpr size_t suffix_size = sizeof(suffix) - 1;
    if (path.size() <= suffix_size || path.compare(path.size() - suffix_size, suffix_size, suffix) != 0)
        return false;
    const std::string base = path.substr(0, path.size() - suffix_size);
    const size_t base_slash = base.find_last_of('/');
    if (base_slash == std::string::npos) return false;
    const std::string name = base.substr(base_slash + 1);
    if (name == "Trash" || name == ".Trash" || name.rfind(".Trash-", 0) == 0) return true;
    if (name.empty()) return false;
    for (unsigned char c : name)
        if (c < '0' || c > '9') return false;
    const std::string parent = base.substr(0, base_slash);
    const size_t parent_slash = parent.find_last_of('/');
    return parent.substr(parent_slash == std::string::npos ? 0 : parent_slash + 1) == ".Trash";
}

// Prepare the per-user Trash and its files/info directories. Pin each level and reject the final
// path component if it is a symlink; callers can then use the conventional paths without an
// existing Trash entry silently redirecting a delete elsewhere.
inline bool EnsurePrivate(const std::string& base) {
    std::error_code create_error;
    std::filesystem::create_directories(base, create_error);
    if (create_error) return false;

    const int root_fd = open(base.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (root_fd < 0) return false;
    auto private_directory = [](int fd) {
        struct stat st {};
        return fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid() &&
               fchmod(fd, 0700) == 0;
    };
    bool ok = private_directory(root_fd);
    for (const char* child : {"files", "info"}) {
        if (!ok) break;
        if (mkdirat(root_fd, child, 0700) != 0 && errno != EEXIST) { ok = false; break; }
        const int fd = openat(root_fd, child, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) { ok = false; break; }
        ok = private_directory(fd);
        close(fd);
    }
    close(root_fd);
    return ok;
}

}  // namespace aurora::ui::trash_dirs

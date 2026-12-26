#include "../trash_dirs.h"

#include <cstdio>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <unistd.h>

namespace fs = std::filesystem;

static int failures = 0;
static void check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

static bool private_directory(const fs::path& path) {
    struct stat st {};
    return lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid() &&
           (st.st_mode & 0777) == 0700;
}

int main() {
    const std::pair<const char*, bool> paths[] = {
        {"/home/arti/.local/share/Trash/files", true},
        {"/mnt/usb/.Trash-1000/files", true},
        {"/mnt/usb/.Trash/1000/files", true},
        {"/home/arti/files", false},
        {"/home/arti/.local/share/Trash/files/child", false},
        {"/mnt/usb/.Trashish/1000/files", false},
    };
    for (const auto& [path, expected] : paths)
        check(aurora::ui::trash_dirs::IsFilesPath(path) == expected,
              "Trash files path classification matches its layout");

    char temp[] = "/tmp/aurora-trash-dirs.XXXXXX";
    char* root_text = mkdtemp(temp);
    check(root_text != nullptr, "temporary root created");
    if (!root_text) return 1;
    const fs::path root(root_text);

    const fs::path nested = root / "missing" / "parents" / "Trash";
    check(aurora::ui::trash_dirs::EnsurePrivate(nested.string()),
          "nested per-user Trash is created");
    check(private_directory(nested), "Trash directory is private and user-owned");
    check(private_directory(nested / "files"), "Trash files directory is private and user-owned");
    check(private_directory(nested / "info"), "Trash info directory is private and user-owned");

    const fs::path outside = root / "outside";
    fs::create_directory(outside);
    const fs::path redirected = root / "redirected" / "Trash";
    fs::create_directories(redirected);
    fs::create_directory_symlink(outside, redirected / "files");
    check(!aurora::ui::trash_dirs::EnsurePrivate(redirected.string()),
          "Trash files symlink is refused");
    check(fs::is_empty(outside), "the directory targeted by the symlink remains untouched");

    const fs::path linked_root = root / "linked";
    fs::create_directory_symlink(outside, linked_root);
    check(!aurora::ui::trash_dirs::EnsurePrivate(linked_root.string()),
          "Trash root symlink is refused");

    fs::remove_all(root);
    if (failures) std::fprintf(stderr, "trash dirs: %d failures\n", failures);
    else std::puts("trash dirs: ok");
    return failures ? 1 : 0;
}

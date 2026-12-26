#include "folder_state.h"

#include <cstdio>

namespace {
int checks = 0;
int fails = 0;
void check(bool ok, const char* label) {
    ++checks;
    if (!ok) { ++fails; std::fprintf(stderr, "FAIL: %s\n", label); }
}
Json record(int stamp) {
    Json value = Json::MakeObject();
    value.set("last_used", Json::MakeInt(stamp));
    return value;
}
}

int main() {
    Json disk = Json::MakeObject();
    disk.set("/a", record(10));
    disk.set("/b", record(20));
    Json local = Json::MakeObject();
    local.set("/a", record(30));
    local.set("/c", record(15));

    Json merged = aurora::ui::folder_state::MergeRecent(local, disk, 256, 4096);
    check(merged.members().size() == 3, "merge retains unrelated folder edits");
    check(aurora::ui::folder_state::last_used(*merged.get("/a")) == 30,
          "newer local record replaces older disk record");
    check(aurora::ui::folder_state::last_used(*merged.get("/b")) == 20,
          "disk-only folder survives a stale window save");

    Json capped = aurora::ui::folder_state::MergeRecent(local, disk, 2, 4096);
    check(capped.members().size() == 2 && capped.get("/a") && capped.get("/b"),
          "folder-count cap retains the most recently used records");
    Json tiny = aurora::ui::folder_state::MergeRecent(local, disk, 256, 48);
    check(tiny.members().size() <= 1, "serialized-size cap bounds the merged state");

    const auto bookmarks = aurora::ui::folder_state::MergeBookmarks(
        {"/base", "/remove"}, {"/base", "/local"}, {"/base", "/remove", "/remote"});
    check(bookmarks == std::vector<std::string>({"/remote", "/base", "/local"}),
          "bookmark merge preserves remote additions and local additions while applying local removals");

    std::printf("test_folder_state: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}

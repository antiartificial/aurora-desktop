// Unit tests for atlas::TabModel: folder and saved-query tabs, closing floor (>= 1 tab),
// activation, cycling, and tab title formatting.
#include "../demo/atlas_tabs.h"

#include <cstdio>
#include <string>

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); \
                          printf(__VA_ARGS__); printf("\n"); } } while (0)

int main() {
    // 1. Default single tab: tab bar hidden, cannot close the sole remaining tab.
    {
        atlas::TabModel tabs("/home/arti", 0);
        CHECK(tabs.Count() == 1 && tabs.ActiveIndex() == 0, "starts with 1 active tab");
        CHECK(!tabs.ShowTabBar(), "tab bar hidden when 1 tab open");
        CHECK(!tabs.CloseTab(0), "cannot close the only remaining tab");
        CHECK(!tabs.CloseActiveTab() && tabs.Count() == 1, "CloseActiveTab keeps 1 tab");
        CHECK(tabs.TitleAt(0, "/home/arti") == "Home", "home folder titled Home");
        CHECK(tabs.TitleAt(0, "/other") == "arti", "non-home folder titled by basename");
    }

    // 2. Folder and saved-query tabs preserve independent state.
    {
        atlas::TabModel tabs("/home/arti/Docs", 0);
        tabs.Active().history = {"/home/arti"};
        tabs.Active().filter = "pdf";
        tabs.Active().selection = {"/home/arti/Docs/spec.pdf"};

        const size_t t1 = tabs.NewFolderTab("/tmp/work", 2, true);
        CHECK(t1 == 1 && tabs.Count() == 2 && tabs.ActiveIndex() == 1, "new folder tab activated");
        CHECK(tabs.ShowTabBar(), "tab bar visible with > 1 tab");
        CHECK(tabs.Active().kind == atlas::TabKind::Folder && tabs.Active().path == "/tmp/work" &&
                  tabs.Active().view_mode == 2,
              "new folder tab state set");

        const size_t t2 = tabs.NewQueryTab("recent-exports", "Recent exports", 42, true);
        CHECK(t2 == 2 && tabs.Count() == 3 && tabs.ActiveIndex() == 2, "new query tab activated");
        CHECK(tabs.Active().kind == atlas::TabKind::Query &&
                  tabs.Active().query_name == "recent-exports" &&
                  tabs.Active().as_of_seq == 42,
              "query tab state preserved");
        CHECK(tabs.TitleAt(2) == "Query: Recent exports", "query tab title formatted: %s",
              tabs.TitleAt(2).c_str());

        // Original folder tab state untouched.
        CHECK(tabs.At(0).filter == "pdf" && tabs.At(0).history.size() == 1 &&
                  tabs.At(0).selection.size() == 1,
              "tab 0 folder state preserved across tab additions");

        // 3. NextTab / PrevTab wraparound cycling.
        CHECK(tabs.NextTab() == 0, "NextTab wraps 2 -> 0");
        CHECK(tabs.NextTab() == 1, "NextTab advances 0 -> 1");
        CHECK(tabs.PrevTab() == 0, "PrevTab moves 1 -> 0");
        CHECK(tabs.PrevTab() == 2, "PrevTab wraps 0 -> 2");
        CHECK(!tabs.ActivateTab(99), "out-of-range ActivateTab returns false");
        CHECK(tabs.ActivateTab(1) && tabs.ActiveIndex() == 1, "ActivateTab selects tab 1");

        // 4. Closing tabs adjusts active index cleanly.
        CHECK(tabs.CloseTab(0), "closing earlier tab succeeds");
        CHECK(tabs.Count() == 2 && tabs.ActiveIndex() == 0 && tabs.Active().path == "/tmp/work",
              "closing tab before active shifts active index down to keep same tab active");

        CHECK(tabs.CloseTab(1), "closing second tab returns to single-tab mode");
        CHECK(tabs.Count() == 1 && !tabs.ShowTabBar() && tabs.ActiveIndex() == 0,
              "tab bar hides again when back to 1 tab");
        CHECK(!tabs.CloseTab(0), "last remaining tab still protected");
    }

    // 5. Title formatting edge cases: root, trailing slash, untitled query, bidi spoof controls.
    {
        atlas::TabState root;
        root.kind = atlas::TabKind::Folder;
        root.path = "/";
        CHECK(atlas::TabModel::FormatTabTitle(root) == "Filesystem", "root titled Filesystem");

        atlas::TabState trailing;
        trailing.kind = atlas::TabKind::Folder;
        trailing.path = "/var/log/";
        CHECK(atlas::TabModel::FormatTabTitle(trailing) == "log", "trailing slash stripped");

        atlas::TabState spoof;
        spoof.kind = atlas::TabKind::Folder;
        spoof.path = "/tmp/dir\xe2\x80\xae" "fdp";
        CHECK(atlas::TabModel::FormatTabTitle(spoof) == "dir<U+202E>fdp",
              "RLO control escaped in tab title, got %s",
              atlas::TabModel::FormatTabTitle(spoof).c_str());

        atlas::TabState untitled_q;
        untitled_q.kind = atlas::TabKind::Query;
        untitled_q.query_name = "images-today";
        CHECK(atlas::TabModel::FormatTabTitle(untitled_q) == "Query: images-today",
              "query without title falls back to name");
    }

    printf("test_atlas_tabs: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}

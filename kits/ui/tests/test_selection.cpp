#include "selection.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace aurora::ui;

static int checks = 0;
static int fails = 0;
#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        ++checks;                                                              \
        if (!(cond)) {                                                         \
            ++fails;                                                           \
            std::printf("  FAIL %s:%d: ", __FILE__, __LINE__);                 \
            std::printf(__VA_ARGS__);                                          \
            std::printf("\n");                                                 \
        }                                                                      \
    } while (0)

static SelectionItem make_item(int idx) {
    return SelectionItem{
        "/home/arti/file_" + std::to_string(idx) + ".txt",
        "file_" + std::to_string(idx) + ".txt",
        "text/plain",
        false,
    };
}

int main() {
    // 1. Default empty state.
    Selection sel;
    CHECK(sel.Empty(), "default selection is empty");
    CHECK(sel.Count() == 0, "default count is 0");
    CHECK(sel.anchor == -1 && sel.cursor == -1, "default anchor and cursor are -1");
    CHECK(sel.Paths().empty(), "default Paths() is empty");
    CHECK(sel.Single() == nullptr, "default Single() is nullptr");
    CHECK(!sel.ContainsPath("/anything"), "empty selection contains no path");
    CHECK(sel.Summary().empty(), "empty Summary() is empty");

    // 2. SelectOnly + Single + ContainsPath + Summary.
    SelectionItem photo{"/home/arti/photo.png", "photo.png", "image/png", false};
    sel.SelectOnly(2, photo);
    CHECK(!sel.Empty() && sel.Count() == 1, "SelectOnly sets 1 item");
    CHECK(sel.anchor == 2 && sel.cursor == 2, "SelectOnly sets anchor and cursor to index");
    CHECK(sel.Single() != nullptr && *sel.Single() == photo, "Single() returns the sole item");
    CHECK(sel.ContainsPath("/home/arti/photo.png"), "ContainsPath matches selected path");
    CHECK(!sel.ContainsPath("/home/arti/other.png"), "ContainsPath rejects absent path");
    CHECK(sel.Summary() == "photo.png", "Summary returns item name, got '%s'", sel.Summary().c_str());

    // Summary basename fallback when name is empty.
    Selection basename_sel;
    basename_sel.SelectOnly(0, SelectionItem{"/var/log/syslog", "", "text/plain", false});
    CHECK(basename_sel.Summary() == "syslog", "Summary falls back to basename, got '%s'",
          basename_sel.Summary().c_str());
    basename_sel.SelectOnly(0, SelectionItem{"/", "", "inode/directory", true});
    CHECK(basename_sel.Summary() == "/", "Summary preserves root slash");

    // SelectOnly replaces previous selection and handles invalid input cleanly.
    sel.SelectOnly(5, make_item(5));
    CHECK(sel.Count() == 1 && sel.anchor == 5 && sel.cursor == 5, "SelectOnly replaces selection");
    sel.SelectOnly(-1, photo);
    CHECK(sel.Empty() && sel.anchor == -1 && sel.cursor == -1, "SelectOnly(-1) clears selection");

    // 3. Toggle (Ctrl+Space keyboard disjoint multi-select).
    Selection disjoint;
    CHECK(disjoint.Toggle(1, make_item(1)), "Toggle adds first item");
    CHECK(disjoint.Count() == 1 && disjoint.anchor == 1 && disjoint.cursor == 1,
          "Toggle sets anchor and cursor");
    CHECK(disjoint.Toggle(4, make_item(4)), "Toggle adds disjoint second item");
    CHECK(disjoint.Count() == 2 && disjoint.anchor == 4 && disjoint.cursor == 4,
          "Toggle appends disjoint item and updates cursor/anchor");
    CHECK(disjoint.Single() == nullptr, "Single() is nullptr with 2 items");
    CHECK(disjoint.Summary() == "2 items", "Summary formats plural count");
    const std::vector<std::string> paths = disjoint.Paths();
    CHECK(paths.size() == 2 && paths[0] == "/home/arti/file_1.txt" &&
              paths[1] == "/home/arti/file_4.txt",
          "Paths() preserves selection order");

    // Toggle off an existing item.
    CHECK(!disjoint.Toggle(1, make_item(1)), "Toggle removes already selected item");
    CHECK(disjoint.Count() == 1 && disjoint.cursor == 1, "Toggle off removes item and sets cursor");
    CHECK(disjoint.Single() != nullptr && disjoint.Single()->path == "/home/arti/file_4.txt",
          "remaining item survives toggle off");

    // Toggle off the last item.
    CHECK(!disjoint.Toggle(4, make_item(4)), "Toggle removes final item");
    CHECK(disjoint.Empty() && disjoint.anchor == -1 && disjoint.cursor == 4,
          "toggling last item off empties selection, resets anchor, preserves cursor");

    // Toggle with empty path is ignored without corrupting items.
    CHECK(!disjoint.Toggle(2, SelectionItem{"", "", "", false}), "empty path toggle returns false");
    CHECK(disjoint.Empty() && disjoint.cursor == 2, "empty path toggle only moves cursor");

    // 4. ExtendRange (forward, backward, re-extend, preserving anchor).
    auto resolver = [](int i) -> SelectionItem {
        if (i < 0 || i >= 15) return {};
        return make_item(i);
    };

    Selection range;
    range.SelectOnly(3, resolver(3));
    range.ExtendRange(6, resolver);  // forward: 3..6
    CHECK(range.anchor == 3, "forward ExtendRange preserves anchor (3), got %d", range.anchor);
    CHECK(range.cursor == 6, "forward ExtendRange moves cursor to 6, got %d", range.cursor);
    CHECK(range.Count() == 4, "forward ExtendRange selects 4 items, got %zu", range.Count());
    CHECK(range.Paths() == std::vector<std::string>({"/home/arti/file_3.txt",
                                                     "/home/arti/file_4.txt",
                                                     "/home/arti/file_5.txt",
                                                     "/home/arti/file_6.txt"}),
          "forward ExtendRange items are in order");

    range.ExtendRange(1, resolver);  // backward past anchor: 1..3
    CHECK(range.anchor == 3, "backward ExtendRange preserves anchor (3), got %d", range.anchor);
    CHECK(range.cursor == 1, "backward ExtendRange moves cursor to 1, got %d", range.cursor);
    CHECK(range.Count() == 3, "backward ExtendRange selects 3 items, got %zu", range.Count());
    CHECK(range.Paths() == std::vector<std::string>({"/home/arti/file_1.txt",
                                                     "/home/arti/file_2.txt",
                                                     "/home/arti/file_3.txt"}),
          "backward ExtendRange items are sorted ascending");

    // Extend from 0 to 11 -> 12 items summary check.
    Selection twelve;
    twelve.SelectOnly(0, resolver(0));
    twelve.ExtendRange(11, resolver);
    CHECK(twelve.Count() == 12 && twelve.Summary() == "12 items",
          "Summary formats '12 items', got '%s'", twelve.Summary().c_str());

    // ExtendRange when anchor is unset initializes anchor from cursor (or to_index).
    Selection from_cursor;
    from_cursor.cursor = 2;
    from_cursor.ExtendRange(4, resolver);
    CHECK(from_cursor.anchor == 2 && from_cursor.cursor == 4 && from_cursor.Count() == 3,
          "ExtendRange initializes anchor from cursor when unset");

    // ExtendRange skips empty paths returned by resolver.
    Selection sparse;
    sparse.SelectOnly(0, make_item(0));
    sparse.ExtendRange(2, [](int i) -> SelectionItem {
        if (i == 1) return {};
        return make_item(i);
    });
    CHECK(sparse.Count() == 2 && sparse.ContainsPath("/home/arti/file_0.txt") &&
              sparse.ContainsPath("/home/arti/file_2.txt"),
          "ExtendRange skips unresolved empty entries");

    // 5. Equality operators and Clear.
    Selection a = range;
    Selection b = range;
    CHECK(a == b && !(a != b), "equal selections compare equal");
    b.cursor = 9;
    CHECK(a != b && !(a == b), "selections with different cursor compare unequal");

    a.Clear();
    CHECK(a.Empty() && a.anchor == -1 && a.cursor == -1, "Clear resets items, anchor, and cursor");

    std::printf("test_selection: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}

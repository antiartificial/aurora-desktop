#include "shelf.h"
#include "demo/atlas_chrome.h"

#include <cmath>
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

int main() {
    // 1. Empty shelf invariants.
    ShelfModel shelf;
    CHECK(shelf.Empty() && shelf.Count() == 0, "new shelf is empty");
    CHECK(shelf.Paths().empty(), "empty shelf has no paths");
    CHECK(shelf.AsSelection().Empty(), "empty shelf projects to empty Selection");
    CHECK(shelf.GroupedByProvenance().empty(), "empty shelf has no provenance groups");
    CHECK(shelf.Summary().empty(), "empty shelf has empty summary");
    CHECK(!shelf.Remove("/nonexistent"), "removing missing path returns false");
    CHECK(!shelf.StageItem(SelectionItem{"", "empty", "", false}), "empty path is refused");

    // 2. Cross-folder staging with deduplication preserving insertion order.
    Selection folder_a;
    folder_a.items.push_back(SelectionItem{"/photos/trip/a.png", "a.png", "image/png", false});
    folder_a.items.push_back(SelectionItem{"/photos/trip/b.png", "b.png", "image/png", false});

    Selection folder_b;
    folder_b.items.push_back(SelectionItem{"/photos/trip/b.png", "b.png", "image/png", false});  // dup
    folder_b.items.push_back(SelectionItem{"/docs/notes.txt", "", "text/plain", false});

    const ShelfProvenance lumen_resize{"org.aurora.lumen", "resize@v1", "ev-101", true};
    CHECK(shelf.Stage(folder_a, lumen_resize) == 2, "stages 2 items from folder_a");
    CHECK(shelf.Stage(folder_b) == 1, "stages 1 new item from folder_b (dedups b.png)");
    CHECK(shelf.Count() == 3, "shelf holds 3 unique items across folders");

    const std::vector<std::string> paths = shelf.Paths();
    CHECK(paths.size() == 3 && paths[0] == "/photos/trip/a.png" &&
              paths[1] == "/photos/trip/b.png" && paths[2] == "/docs/notes.txt",
          "insertion order preserved across folders and dedup");
    CHECK(shelf.Items()[2].item.name == "notes.txt",
          "missing item name falls back to path basename");
    // Re-staging b.png without provenance must NOT erase known provenance.
    CHECK(shelf.Items()[1].provenance.known &&
              shelf.Items()[1].provenance.app == "org.aurora.lumen" &&
              shelf.Items()[1].provenance.verb == "resize@v1",
          "known provenance is preserved when re-staged without provenance");

    // Re-staging notes.txt WITH newly known provenance updates provenance without moving its slot.
    const ShelfProvenance notes_prov{"org.aurora.scribe", "export@v1", "ev-202", true};
    CHECK(!shelf.StageItem(SelectionItem{"/docs/notes.txt", "notes.txt", "text/plain", false},
                           notes_prov),
          "re-staging existing path returns false (not newly added)");
    CHECK(shelf.Paths()[2] == "/docs/notes.txt" && shelf.Items()[2].provenance.known &&
              shelf.Items()[2].provenance.app == "org.aurora.scribe" &&
              shelf.Items()[2].provenance.verb == "export@v1",
          "re-staging existing path updates provenance when newly known without moving slot");

    // 3. Provenance grouping: 3 items from org.aurora.lumen / resize@v1 + 1 scribe + 2 unattributed.
    CHECK(shelf.StageItem(SelectionItem{"/photos/out/c.png", "c.png", "image/png", false},
                          lumen_resize),
          "stages third lumen/resize item");
    CHECK(shelf.StageItem(SelectionItem{"/tmp/raw1.bin", "raw1.bin", "", false}),
          "stages unattributed raw1.bin");
    CHECK(shelf.StageItem(SelectionItem{"/tmp/raw2.bin", "raw2.bin", "", false},
                          ShelfProvenance{"", "", "", true}),
          "known=true with empty app/verb normalizes to unattributed");

    const std::vector<ProvenanceGroup> groups = shelf.GroupedByProvenance();
    CHECK(groups.size() == 3, "expected 3 groups (2 attributed + 1 unattributed), got %zu",
          groups.size());
    if (groups.size() == 3) {
        CHECK(groups[0].app == "org.aurora.lumen" && groups[0].verb == "resize@v1" &&
                  groups[0].indices.size() == 3 &&
                  groups[0].label == "3 items from org.aurora.lumen / resize@v1",
              "first group matches 3 lumen/resize items (got '%s')", groups[0].label.c_str());
        CHECK(groups[0].indices[0] == 0 && groups[0].indices[1] == 1 && groups[0].indices[2] == 3,
              "first group indices match exact staged positions");
        CHECK(groups[1].app == "org.aurora.scribe" && groups[1].verb == "export@v1" &&
                  groups[1].indices.size() == 1 &&
                  groups[1].label == "1 item from org.aurora.scribe / export@v1",
              "second group matches 1 scribe/export item (got '%s')", groups[1].label.c_str());
        CHECK(groups[2].app.empty() && groups[2].verb.empty() && groups[2].indices.size() == 2 &&
                  groups[2].label == "2 unattributed items",
              "third group separates unattributed items cleanly (got '%s')",
              groups[2].label.c_str());
    }
    CHECK(shelf.Summary() == "6 staged items · 2 sources",
          "multi-source summary is concise (got '%s')", shelf.Summary().c_str());

    // 4. AsSelection projection.
    const Selection proj = shelf.AsSelection();
    CHECK(proj.Count() == 6 && proj.anchor == 0 && proj.cursor == 0 &&
              proj.ContainsPath("/photos/trip/a.png") && proj.ContainsPath("/tmp/raw2.bin"),
          "AsSelection projects all staged items cleanly");

    // 5. Remove, RemoveAt, single-source summary, Clear.
    CHECK(shelf.Remove("/docs/notes.txt"), "Remove deletes matching path");
    CHECK(!shelf.ContainsPath("/docs/notes.txt") && shelf.Count() == 5,
          "removed path is gone and count decremented");
    CHECK(shelf.Remove("/tmp/raw1.bin") && shelf.Remove("/tmp/raw2.bin"),
          "removes both unattributed items");
    CHECK(shelf.Count() == 3 && shelf.Summary() == "3 items from org.aurora.lumen / resize@v1",
          "single attributed group summary uses exact group label (got '%s')",
          shelf.Summary().c_str());
    CHECK(shelf.RemoveAt(1) && shelf.Count() == 2 && shelf.Paths()[0] == "/photos/trip/a.png" &&
              shelf.Paths()[1] == "/photos/out/c.png",
          "RemoveAt removes index and preserves order");
    CHECK(!shelf.RemoveAt(99), "RemoveAt out of bounds returns false");

    shelf.Clear();
    CHECK(shelf.Empty() && shelf.Count() == 0 && shelf.Summary().empty(), "Clear empties shelf");

    // 6. ShelfBar UI widget: 0 px when empty, renders cleanly when non-empty, click interactions.
    Env env;
    float sys_sz = 0.0f;
    if (!au_font_system("plain", &env.font, &sys_sz)) env.font = au_font{};
    if (!au_font_system("bold", &env.bold, &sys_sz)) env.bold = env.font;
    env.italic = env.font;
    env.bold_italic = env.bold;
    env.size = Env::kBaseSize;

    State<int> rev(0);
    std::string removed_path;
    int cleared_count = 0;
    Desc bar = atlas::ShelfBar(
        &shelf, &rev,
        [&](const std::string& p) {
            removed_path = p;
            shelf.Remove(p);
            rev.set(rev.get() + 1);
        },
        [&] {
            ++cleared_count;
            shelf.Clear();
            rev.set(rev.get() + 1);
        }).name("shelfbar");

    CHECK(std::string(bar->Role()) == "region", "ShelfBar exposes semantic region role");

    const Size empty_sz = bar->Measure(env, Constraints{960.0f, 640.0f});
    CHECK(empty_sz.h == 0.0f, "ShelfBar measures 0 px tall when empty (got %.1f)", empty_sz.h);
    bar->Place(Rect{0.0f, 0.0f, 960.0f, empty_sz.h});
    CHECK(bar->HitTest(10.0f, 0.0f) == nullptr, "empty ShelfBar does not intercept hit tests");

    // Stage items and verify non-empty measure, draw at 1.0 & 1.45 scale, and click handlers.
    shelf.StageItem(SelectionItem{"/a/first.png", "first.png", "image/png", false}, lumen_resize);
    shelf.StageItem(SelectionItem{"/b/second.png", "second.png", "image/png", false}, lumen_resize);
    rev.set(rev.get() + 1);

    const Size filled_sz = bar->Measure(env, Constraints{960.0f, 640.0f});
    CHECK(filled_sz.h == atlas::ShelfBarNode::kHeight,
          "non-empty ShelfBar measures to kHeight (got %.1f)", filled_sz.h);

    for (double scale : {1.0, 1.45}) {
        au_surface* sf = au_surface_new(960, 40, scale);
        CHECK(sf != nullptr, "allocated offscreen surface at scale %.2f", scale);
        if (sf) {
            au_clear(sf, env.content);
            bar->Place(Rect{0.0f, 0.0f, 960.0f, filled_sz.h});
            bar->Draw(sf, env);
            au_surface_free(sf);
        }
    }
    CHECK(bar->HitTest(20.0f, 16.0f) == bar.get(), "non-empty ShelfBar responds to HitTest");

    // Clicking the trailing Clear button clears the shelf.
    bar->OnPressAt(960.0f - 20.0f, 16.0f, 1);
    CHECK(cleared_count == 1 && shelf.Empty(), "clicking Clear button clears shelf");
    CHECK(bar->Measure(env, Constraints{960.0f, 640.0f}).h == 0.0f,
          "ShelfBar collapses back to 0 px after Clear");

    std::printf("test_shelf: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}

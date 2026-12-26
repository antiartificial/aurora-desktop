// Atlas stage 1, "the frame": the parts of docs/atlas-design.md sections 2, 3 and 5 that are a
// number rather than a picture, checked without a compositor.
//
// What is here and what is not. The checks that are geometry or text -- the column rule over
// Atlas's OWN ColumnSpecs, the em dash, the date formats, the band heights, the status line's
// two halves -- are reachable headless and are here. The ones that are a pixel on a running
// window (the zebra, the hover fill, the halo after an arrow key, the hover damage fraction)
// are driven against the real binary by harness/atlas-shots, because a headless list has no
// window and the halo follows the window's keyboard_driven flag.
//
// Every drawing claim runs at scale 1.0 AND 1.45. Three bugs in this repo in one day appeared
// only at a fractional scale, one of which displaced 140 of 145 rows.
#include "filebrowse.h"
#include "demo/atlas_chrome.h"
#include "../gallery_layout.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace aurora::ui;
using namespace aurora::ui::browse;

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static float sum(const std::vector<float>& v) {
    float t = 0;
    for (float f : v) t += f;
    return t;
}

static uint32_t at(au_surface* s, float x, float y) {
    const double sc = au_surface_scale(s);
    const int px = (int)(x * sc), py = (int)(y * sc);
    if (px < 0 || py < 0 || px >= au_surface_px_w(s) || py >= au_surface_px_h(s)) return 0;
    return au_surface_pixels(s)[(size_t)py * au_surface_px_w(s) + px] & 0xFFFFFFu;
}
static uint32_t rgb(au_color c) { return ((uint32_t)c.r << 16) | ((uint32_t)c.g << 8) | c.b; }

static void lay(const Desc& d, const Env& e, Rect box) {
    d->Measure(e, Constraints{box.w, box.h});
    d->Place(box);
}

// A directory with one folder and one file, which is all the cell rules need.
static std::string make_dir() {
    char tmpl[] = "/tmp/atlasframe.XXXXXX";
    const char* d = mkdtemp(tmpl);
    if (!d) return std::string();
    const std::string dir = d;
    mkdir((dir + "/Pictures").c_str(), 0755);
    FILE* f = fopen((dir + "/note.txt").c_str(), "wb");
    if (f) { fputs("hello", f); fclose(f); }
    return dir;
}
static void rm_dir(const std::string& d) {
    unlink((d + "/note.txt").c_str());
    rmdir((d + "/Pictures").c_str());
    rmdir(d.c_str());
}

#ifdef __linux__
static void directory_reader_watcher_checks() {
    char tmpl[] = "/tmp/atlaswatch.XXXXXX";
    const char* created = mkdtemp(tmpl);
    CHECK(created != nullptr, "directory watcher fixture exists");
    if (!created) return;
    const std::string root = created;
    const std::string item = root + "/item.txt";
    const std::string backup = root + "/item.txt~";
    const std::string temporary = root + "/.item.txt.tmp";
    auto write_file = [](const std::string& path, const char* bytes) {
        FILE* f = fopen(path.c_str(), "wb");
        if (!f) return false;
        fputs(bytes, f);
        fclose(f);
        return true;
    };
    CHECK(write_file(item, "initial"), "watcher fixture file is written");

    struct Snapshot {
        std::chrono::steady_clock::time_point published;
        bool changed = false;
        std::vector<std::string> names;
    };
    std::mutex mu;
    std::condition_variable cv;
    std::vector<Snapshot> snapshots;
    {
        DirectoryReader reader([&](uint64_t, DirectoryScan scan) {
            Snapshot snapshot;
            snapshot.published = std::chrono::steady_clock::now();
            snapshot.changed = scan.changed_on_disk;
            for (const auto& entry : scan.entries) snapshot.names.push_back(entry->name);
            {
                std::lock_guard<std::mutex> lock(mu);
                snapshots.push_back(std::move(snapshot));
            }
            cv.notify_all();
        });
        reader.Request(root);
        {
            std::unique_lock<std::mutex> lock(mu);
            CHECK(cv.wait_for(lock, std::chrono::seconds(2), [&] { return !snapshots.empty(); }),
                  "watcher publishes its initial directory snapshot");
        }

        const auto delete_started = std::chrono::steady_clock::now();
        CHECK(unlink(item.c_str()) == 0, "external delete succeeds");
        bool delete_published = false;
        std::chrono::milliseconds delete_elapsed{0};
        {
            std::unique_lock<std::mutex> lock(mu);
            delete_published = cv.wait_for(lock, std::chrono::milliseconds(1200), [&] {
                return std::any_of(snapshots.begin(), snapshots.end(), [](const Snapshot& s) {
                    return s.changed && std::find(s.names.begin(), s.names.end(), "item.txt") == s.names.end();
                });
            });
            if (delete_published) {
                const auto published = std::find_if(snapshots.begin(), snapshots.end(), [](const Snapshot& s) {
                    return s.changed && std::find(s.names.begin(), s.names.end(), "item.txt") == s.names.end();
                });
                delete_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    published->published - delete_started);
            }
        }
        CHECK(delete_published, "external deletion produces a refreshed snapshot");
        CHECK(delete_published && delete_elapsed < std::chrono::milliseconds(200),
              "external deletion is published within 200 ms (observed %lld ms)",
              static_cast<long long>(delete_elapsed.count()));

        CHECK(write_file(item, "old contents"), "atomic-save fixture source is written");
        {
            std::unique_lock<std::mutex> lock(mu);
            cv.wait_for(lock, std::chrono::seconds(2), [&] {
                return !snapshots.empty() && snapshots.back().changed &&
                       std::find(snapshots.back().names.begin(), snapshots.back().names.end(), "item.txt") != snapshots.back().names.end();
            });
        }
        size_t atomic_begin = 0;
        {
            std::lock_guard<std::mutex> lock(mu);
            atomic_begin = snapshots.size();
        }
        const bool moved_old = rename(item.c_str(), backup.c_str()) == 0;
        const bool wrote_new = moved_old && write_file(temporary, "replacement contents");
        const bool moved_new = wrote_new && rename(temporary.c_str(), item.c_str()) == 0;
        const bool removed_backup = moved_new && unlink(backup.c_str()) == 0;
        CHECK(moved_old && wrote_new && moved_new && removed_backup,
              "atomic-save rename sequence completes");
        bool final_published = false;
        bool transient_published = false;
        {
            std::unique_lock<std::mutex> lock(mu);
            final_published = cv.wait_for(lock, std::chrono::seconds(2), [&] {
                return std::any_of(snapshots.begin() + std::min(atomic_begin, snapshots.size()), snapshots.end(),
                                   [](const Snapshot& s) {
                    return s.changed && std::find(s.names.begin(), s.names.end(), "item.txt") != s.names.end() &&
                           std::find(s.names.begin(), s.names.end(), "item.txt~") == s.names.end() &&
                           std::find(s.names.begin(), s.names.end(), ".item.txt.tmp") == s.names.end();
                });
            });
            for (size_t i = std::min(atomic_begin, snapshots.size()); i < snapshots.size(); ++i) {
                const auto& s = snapshots[i];
                if (!s.changed) continue;
                const bool has_item = std::find(s.names.begin(), s.names.end(), "item.txt") != s.names.end();
                const bool has_temp = std::find(s.names.begin(), s.names.end(), ".item.txt.tmp") != s.names.end();
                const bool has_backup = std::find(s.names.begin(), s.names.end(), "item.txt~") != s.names.end();
                transient_published = transient_published || !has_item || has_temp || has_backup;
            }
        }
        CHECK(final_published, "atomic save publishes the replacement directory state");
        CHECK(!transient_published, "atomic save does not publish its temporary or missing-file state");

    }

    // Polling mode models a filesystem whose event stream is unavailable or unreliable. An
    // in-place edit does not touch parent metadata, so this refresh can only come from the worker's
    // periodic child fingerprint, not an event on the child or an old queued create snapshot.
    {
        std::mutex fallback_mu;
        std::condition_variable fallback_cv;
        std::vector<Snapshot> fallback_snapshots;
        DirectoryReader reader([&](uint64_t, DirectoryScan scan) {
            Snapshot snapshot;
            snapshot.published = std::chrono::steady_clock::now();
            snapshot.changed = scan.changed_on_disk;
            for (const auto& entry : scan.entries) snapshot.names.push_back(entry->name);
            {
                std::lock_guard<std::mutex> lock(fallback_mu);
                fallback_snapshots.push_back(std::move(snapshot));
            }
            fallback_cv.notify_all();
        }, DirectoryReader::WatchPolicy::Polling);
        reader.Request(root);
        {
            std::unique_lock<std::mutex> lock(fallback_mu);
            CHECK(fallback_cv.wait_for(lock, std::chrono::seconds(2),
                                       [&] { return !fallback_snapshots.empty(); }),
                  "fallback watcher publishes its initial snapshot");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const auto fallback_started = std::chrono::steady_clock::now();
        CHECK(write_file(item, "changed through metadata fingerprint"),
              "unwatched child metadata update succeeds");
        bool fallback_published = false;
        std::chrono::milliseconds fallback_elapsed{0};
        {
            std::unique_lock<std::mutex> lock(fallback_mu);
            fallback_published = fallback_cv.wait_for(lock, std::chrono::seconds(2), [&] {
                return std::any_of(fallback_snapshots.begin(), fallback_snapshots.end(),
                                   [](const Snapshot& s) {
                    return s.changed && std::find(s.names.begin(), s.names.end(), "item.txt") != s.names.end();
                });
            });
            if (fallback_published) {
                const auto published = std::find_if(fallback_snapshots.begin(), fallback_snapshots.end(),
                                                    [](const Snapshot& s) {
                    return s.changed && std::find(s.names.begin(), s.names.end(), "item.txt") != s.names.end();
                });
                fallback_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    published->published - fallback_started);
            }
        }
        CHECK(fallback_published,
              "periodic child fingerprint publishes an in-place update without child watches");
        CHECK(fallback_published && fallback_elapsed >= std::chrono::milliseconds(300) &&
                  fallback_elapsed < std::chrono::seconds(2),
              "unwatched child refresh follows the 500 ms fingerprint cadence (observed %lld ms)",
              static_cast<long long>(fallback_elapsed.count()));
    }

    unlink(item.c_str());
    unlink(backup.c_str());
    unlink(temporary.c_str());
    rmdir(root.c_str());
}
#endif

int main() {
    // A fixed zone, because "Today" is computed against LOCAL midnight: a date test that ran in
    // the machine's zone would pass or fail depending on where the machine is.
    setenv("TZ", "UTC", 1);
    tzset();

    Env e;

#ifdef __linux__
    directory_reader_watcher_checks();
#endif

    // Gallery geometry is deterministic, bounded, and collision-free. Stable file-kind aspect
    // inputs keep cards fixed while optional stat metadata arrives asynchronously.
    {
        const std::vector<float> aspects{1.28f, 0.82f, 0.90f, 1.08f, 1.0f, 1.28f, 0.82f};
        const auto a = gallery::Compute(640, aspects);
        const auto b = gallery::Compute(640, aspects);
        CHECK(a.tiles.size() == aspects.size(), "gallery lays out each item");
        CHECK(a.columns >= 2, "gallery uses multiple columns");
        CHECK(a.tiles.size() == b.tiles.size(), "gallery layout is repeatable");
        bool staggered = false;
        for (size_t i = 0; i < a.tiles.size(); ++i) {
            const auto& t = a.tiles[i];
            CHECK(std::isfinite(t.x) && std::isfinite(t.y) && std::isfinite(t.w) && std::isfinite(t.h),
                  "gallery tile %zu has finite geometry", i);
            CHECK(t.x >= 0 && t.y >= 0 && t.x + t.w <= 640.01f,
                  "gallery tile %zu stays in bounds", i);
            CHECK(t.x == b.tiles[i].x && t.y == b.tiles[i].y && t.w == b.tiles[i].w && t.h == b.tiles[i].h,
                  "gallery tile %zu is deterministic", i);
            if (i && t.y != a.tiles[i - 1].y) staggered = true;
            for (size_t j = 0; j < i; ++j) {
                const auto& p = a.tiles[j];
                const bool overlap = t.x < p.x + p.w && p.x < t.x + t.w &&
                                     t.y < p.y + p.h && p.y < t.y + t.h;
                CHECK(!overlap, "gallery tiles %zu and %zu do not overlap", i, j);
            }
        }
        CHECK(staggered, "gallery creates a staggered composition");
        CHECK(gallery::Compute(0, aspects).tiles.empty(), "zero-width gallery is safe");
        CHECK(gallery::Compute(std::numeric_limits<float>::infinity(), aspects).tiles.empty(),
              "non-finite gallery width is safe");

        // A Masonry pane can be continuously resized through widths smaller than its normal
        // gutters and minimum tile size. Layout must stay inside each viewport at every width.
        for (float width : {1.0f, 8.0f, 24.0f, 64.0f, 167.0f, 168.0f, 179.0f, 180.0f, 640.0f}) {
            const auto resized = gallery::Compute(width, aspects);
            CHECK(resized.tiles.size() == aspects.size(),
                  "gallery keeps all tiles at resize width %.1f", width);
            for (const auto& tile : resized.tiles) {
                CHECK(std::isfinite(tile.x) && std::isfinite(tile.y) &&
                          std::isfinite(tile.w) && std::isfinite(tile.h) && tile.w >= 0.0f,
                      "gallery resize geometry is finite at width %.1f", width);
                CHECK(tile.x >= 0.0f && tile.x + tile.w <= width + 0.01f,
                      "gallery tile stays inside %.1f px viewport", width);
                CHECK(gallery::ColumnAt(resized, tile.x + tile.w * 0.5f) == tile.column,
                      "gallery card hit-test matches its computed column at width %.1f", width);
            }
            if (resized.gap > 0.0f && resized.columns > 1) {
                const auto& first = resized.tiles.front();
                const float gutter_x = first.x + first.w + resized.gap * 0.5f;
                CHECK(gallery::ColumnAt(resized, gutter_x) == -1,
                      "gallery gutter is not treated as a card at width %.1f", width);
            }
        }

        const float nan = std::numeric_limits<float>::quiet_NaN();
        const auto malformed = gallery::Compute(320.0f, {nan, 0.0f, -2.0f});
        CHECK(malformed.tiles.size() == 3, "malformed aspect ratios keep a stable tile count");
        for (const auto& tile : malformed.tiles)
            CHECK(std::isfinite(tile.h) && tile.h >= 156.0f && tile.h <= 356.0f,
                  "malformed aspect ratios use bounded fallback card heights");
    }

    // Manual Masonry order is identity based, survives resorting/metadata work, and can be reset.
    {
        char manual_tmpl[] = "/tmp/atlasmanual.XXXXXX";
        const char* manual_dir = mkdtemp(manual_tmpl);
        const std::string root = manual_dir ? manual_dir : "";
        CHECK(!root.empty(), "manual-order fixture directory exists");
        FILE* f = fopen((root + "/a.txt").c_str(), "wb"); if (f) fclose(f);
        f = fopen((root + "/b.txt").c_str(), "wb"); if (f) fclose(f);
        DirRows rows;
        rows.Open(root);
        rows.Sort(0, true);
        const std::string a = root + "/a.txt", b = root + "/b.txt";
        CHECK(rows.RowForIdentity(a) < rows.RowForIdentity(b), "name order starts with a.txt");
        rows.SetManualOrder({b, a});
        CHECK(rows.ManualOrderEnabled(), "manual order enables explicitly");
        CHECK(rows.RowForIdentity(b) < rows.RowForIdentity(a), "manual order places b.txt first");

        // Exercise the actual Masonry widget's local drag token and drop target mapping. The
        // reorder callback receives row indices; Atlas resolves them to stable file identities.
        rows.SetManualOrder({a, b});
        State<int> selected(-1);
        Desc masonry = MasonryView(&rows, selected);
        OnGalleryDragPaths(masonry, [&](int row) {
            return std::vector<std::string>{rows.Identity(row)};
        });
        int reordered_from = -1, reordered_to = -1;
        OnGalleryReorder(masonry, [&](int from, int to) {
            reordered_from = from;
            reordered_to = to;
            const std::string moving = rows.Identity(from);
            const std::string before = rows.Identity(to);
            rows.MoveManual(moving, before);
        });
        lay(masonry, e, Rect{0, 0, 640, 400});
        const auto drag_tiles = gallery::Compute(640.0f, {1.0f, 1.0f});
        CHECK(drag_tiles.tiles.size() == 2, "two Masonry cards are laid out for drag coverage");
        DragData local_drag;
        const auto& first_tile = drag_tiles.tiles[0];
        const auto& second_tile = drag_tiles.tiles[1];
        const bool started = masonry->OnDragStart(second_tile.x + second_tile.w / 2,
                                                   second_tile.y + second_tile.h / 2,
                                                   &local_drag);
        CHECK(started && local_drag.mime == "text/uri-list" &&
                  local_drag.internal_source != 0 && local_drag.internal_identity == b,
              "Masonry starts an identity-bound internal reorder drag");
        CHECK(masonry->CanAcceptDrop(local_drag), "the source Masonry accepts its own reorder drag");

        DragData foreign_drag = local_drag;
        ++foreign_drag.internal_source;
        CHECK(!masonry->CanAcceptDrop(foreign_drag),
              "another Masonry instance cannot use a foreign local reorder token");

        int external_drop_row = -2;
        size_t external_drop_count = 0;
        OnGalleryDrop(masonry, [&](int row, const DragData& data) {
            external_drop_row = row;
            external_drop_count = data.paths.size();
            return true;
        });
        DragData external_drag = DragData::uri_list({"/tmp/incoming.txt"});
        CHECK(masonry->CanAcceptDrop(external_drag), "Masonry accepts an external file URI drop");
        CHECK(masonry->OnDrop(second_tile.x + second_tile.w / 2,
                              second_tile.y + second_tile.h / 2, external_drag) &&
                  external_drop_row == 1 && external_drop_count == 1,
              "external file drop is routed to the hovered folder card");
        CHECK(masonry->OnDrop(639.0f, 399.0f, external_drag) && external_drop_row == -1,
              "external drop in empty gallery space targets the current folder");

        const bool dropped = masonry->OnDrop(first_tile.x + first_tile.w / 2,
                                              first_tile.y + first_tile.h / 2,
                                              local_drag);
        CHECK(dropped && reordered_from == 1 && reordered_to == 0,
              "dropping on a card maps to its target row");
        CHECK(rows.RowForIdentity(b) < rows.RowForIdentity(a),
              "the identity reorder callback moves the dropped card before its target");

        rows.MoveManual(a, b);
        CHECK(rows.RowForIdentity(a) < rows.RowForIdentity(b), "manual move places identity before target");
        rows.ClearManualOrder();
        CHECK(!rows.ManualOrderEnabled(), "manual order resets explicitly");
        CHECK(rows.RowForIdentity(a) < rows.RowForIdentity(b), "reset restores natural name sort");
        unlink(a.c_str()); unlink(b.c_str());
        rmdir(root.c_str());
    }

    float sys_size = 0;
    const bool have_font = au_font_system("plain", &e.font, &sys_size) != 0;
    if (!au_font_system("bold", &e.bold, &sys_size)) e.bold = e.font;
    if (!au_font_system("italic", &e.italic, &sys_size)) e.italic = e.font;
    e.size = default_base_size();
    if (!have_font) printf("  (no system font: the drawing checks are skipped)\n");

    const std::string dir = make_dir();
    if (dir.empty()) { printf("FAIL: no temp directory\n"); return 1; }

    // An older completed scan may already be queued when a new request arrives. Only the
    // current generation may replace the listing, and closing must invalidate it too.
    {
        std::mutex mutex;
        std::condition_variable ready;
        std::vector<std::pair<uint64_t, DirectoryScan>> posted;
        DirectoryReader reader([&](uint64_t generation, DirectoryScan scan) {
            std::lock_guard<std::mutex> lock(mutex);
            posted.emplace_back(generation, std::move(scan));
            ready.notify_one();
        });
        auto wait_for_scan = [&](size_t count) {
            std::unique_lock<std::mutex> lock(mutex);
            return ready.wait_for(lock, std::chrono::seconds(5), [&] { return posted.size() == count; });
        };
        reader.Request(dir);
        const bool first = wait_for_scan(1);
        CHECK(first, "first directory scan completes");
        reader.Request(dir + "/Pictures");
        const bool second = wait_for_scan(2);
        CHECK(second, "second directory scan completes");
        if (first && second) {
            CHECK(!reader.IsCurrent(posted[0].first), "queued completion cannot publish old rows");
            CHECK(reader.IsCurrent(posted[1].first), "current completion can publish");
            CHECK(posted[1].second.error == 0 && posted[1].second.entries.empty(),
                  "empty folder is a successful scan");
        }
        reader.Request(dir + "/missing");
        const bool missing = wait_for_scan(3);
        CHECK(missing, "missing directory scan completes");
        reader.Stop();
        if (missing) {
            CHECK(posted[2].second.error == ENOENT, "missing folder differs from an empty one");
            CHECK(!reader.IsCurrent(posted[2].first), "closing invalidates queued completions");
        }
    }

    // Expanding Places never performs readdir inline. The source reports pending, not an empty
    // result, then invalidates when the worker has cached the directory.
    {
        PlacesTree places(dir, dir + "/Trash");
        std::mutex mutex;
        std::condition_variable ready;
        bool changed = false;
        places.SetOnChange([&] {
            std::lock_guard<std::mutex> lock(mutex);
            changed = true;
            ready.notify_one();
        });
        std::vector<TreeItem> kids;
        CHECK(!places.Children(dir, &kids) && kids.empty(),
              "first Places expansion returns pending without children");
        CHECK(!places.Children(dir, &kids), "a repeated request remains pending until completion");
        {
            std::unique_lock<std::mutex> lock(mutex);
            CHECK(ready.wait_for(lock, std::chrono::seconds(5), [&] { return changed; }),
                  "Places worker completes the requested directory");
        }
        CHECK(places.Children(dir, &kids), "completed Places expansion is served from cache");
        bool found_picture = false;
        for (const TreeItem& item : kids) if (item.label == "Pictures") found_picture = true;
        CHECK(found_picture, "asynchronous Places result contains the child directory");
        places.Stop();
    }

    // A new directory must clear the widget's entire multiselection, even when the cursor
    // binding is already empty. A leftover index may now refer to an unrelated file.
    {
        DirRows rows;
        rows.Open(dir);
        State<int> cursor(-1);
        auto list = ListView(&rows, cursor);
        auto icons = IconView(&rows, cursor);
        au_key select_all{};
        select_all.pressed = true;
        select_all.mods = AU_MOD_CTRL;
        select_all.raw_char = 'a';
        list->OnKey(select_all);
        icons->OnKey(select_all);
        CHECK(ListSelection(list).size() == 2 && IconsSelection(icons).size() == 2,
              "both views selected the old entries");
        ListSetCursor(list, -1);
        IconsClearSelection(icons);
        CHECK(ListSelection(list).empty() && IconsSelection(icons).empty(),
              "neither view keeps stale indices when the listing changes");
    }

    // Atlas keeps Tab contextual inside the active files view: it advances the file cursor, then
    // yields at either edge so the window can continue from the current focus ring.
    {
        DirRows rows;
        rows.Open(dir);
        State<int> cursor(-1);
        auto list = ListView(&rows, cursor, true);
        au_key tab{};
        tab.pressed = true;
        tab.raw_char = '\t';
        CHECK(list->OnKey(tab) && cursor.get() == 0,
              "Tab from the files pane selects its first entry");
        CHECK(list->OnKey(tab) && cursor.get() == 1,
              "Tab in the files pane advances the selection");
        CHECK(!list->OnKey(tab) && cursor.get() == 1,
              "Tab at the final file yields to the next focus component");

        au_key backtab = tab;
        backtab.mods = AU_MOD_SHIFT;
        CHECK(list->OnKey(backtab) && cursor.get() == 0,
              "Shift+Tab moves back through the file pane");
        CHECK(!list->OnKey(backtab) && cursor.get() == 0,
              "Shift+Tab at the first file yields to the previous focus component");
    }

    // An empty collection has no item to focus, so it must not trap Tab in its pane.
    {
        char empty_tmpl[] = "/tmp/atlasempty.XXXXXX";
        const char* empty_path = mkdtemp(empty_tmpl);
        CHECK(empty_path != nullptr, "empty directory fixture exists");
        if (empty_path) {
            DirRows rows;
            rows.Open(empty_path);
            State<int> cursor(-1);
            std::vector<Desc> views{
                ListView(&rows, cursor, true),
                IconView(&rows, cursor, true),
                MasonryView(&rows, cursor, true),
            };
            au_key tab{};
            tab.pressed = true;
            tab.raw_char = '\t';
            for (const Desc& view : views)
                CHECK(view->WantsTabNavigation() && !view->OnKey(tab),
                      "empty file view yields Tab to the next focus component");
            rmdir(empty_path);
        }
    }

    // A refresh or sort changes indices, not the entries a person chose. The same row identity
    // must resolve in both views after the source order changes.
    {
        char tmpl[] = "/tmp/atlasidentity.XXXXXX";
        const char* made = mkdtemp(tmpl);
        const std::string identity_dir = made ? made : "";
        if (!identity_dir.empty()) {
            for (const char* name : {"alpha", "zeta"}) {
                FILE* f = fopen((identity_dir + "/" + name).c_str(), "wb");
                if (f) { fputs(name, f); fclose(f); }
            }
        }
        DirRows rows;
        rows.Open(identity_dir);
        State<int> cursor(-1);
        auto list = ListView(&rows, cursor);
        auto icons = IconView(&rows, cursor);
        const std::string first = rows.Identity(0);
        const std::string last = rows.Identity(rows.Count() - 1);
        CHECK(!first.empty() && !last.empty(), "rows expose stable identities before metadata");
        ListSetSelection(list, {0}, 0);
        IconsSetSelection(icons, {0}, 0);
        rows.Sort(0, false);
        const int moved = rows.RowForIdentity(first);
        CHECK(moved >= 0 && moved != 0, "identity resolves after a sort: row %d", moved);
        ListSetSelection(list, {moved}, moved);
        IconsSetSelection(icons, {moved}, moved);
        CHECK(ListSelection(list) == std::vector<int>{moved} &&
                  IconsSelection(icons) == std::vector<int>{moved} && cursor.get() == moved,
              "list and icon selection follow the same entry identity after sorting");
        const int original_last = rows.RowForIdentity(last);
        CHECK(original_last >= 0, "a second stable identity survives the reorder");
        unlink((identity_dir + "/alpha").c_str());
        unlink((identity_dir + "/zeta").c_str());
        rmdir(identity_dir.c_str());
    }

    // ---- the columns Atlas declares (C5.1, C5.2) -------------------------------------------
    //
    // The numbers are the design's table, not the ones that happened to be in the file: Name
    // flexes from a floor of 160, Size is 84 and right-aligned, Modified is 132, right-aligned
    // and only shown from 600.
    {
        DirRows rows;
        rows.Open(dir);
        const ColumnSpec name = rows.Column(0), size = rows.Column(1), mod = rows.Column(2);
        CHECK(rows.Columns() == 3, "the details view has three columns in stage 1, got %d",
              rows.Columns());
        CHECK(name.flex > 0 && name.min == 160, "Name is the flexible column with a 160 floor: flex %g min %g",
              (double)name.flex, (double)name.min);
        CHECK(size.flex == 0 && size.width == 84 && size.min == 72 && size.align == Align::Right,
              "Size is 84/72, fixed and right-aligned: %g/%g flex %g align %d", (double)size.width,
              (double)size.min, (double)size.flex, (int)size.align);
        CHECK(mod.flex == 0 && mod.width == 132 && mod.min == 96 && mod.align == Align::Right &&
                  mod.visible_from == 600,
              "Modified is 132/96, right-aligned, from 600: %g/%g align %d from %g",
              (double)mod.width, (double)mod.min, (int)mod.align, (double)mod.visible_from);

        // The 960x640 reference window: 200 sidebar, 4 divider, so the list is 756 wide. Every
        // pixel is accounted for, which is exactly what puts the Modified column's right edge
        // 8 px inside the pane (the widget's cell padding) instead of under it.
        const std::vector<float> ref = SolveColumns(&rows, 756);
        CHECK(std::fabs(sum(ref) - 756) < 0.51f,
              "the columns leave %g px unaccounted at the reference width", (double)(756 - sum(ref)));
        CHECK(ref[1] == 84 && ref[2] == 132, "a fixed column must not move: %g %g",
              (double)ref[1], (double)ref[2]);
        CHECK(ref[0] == 756 - 84 - 132, "Name absorbs the slack: %g", (double)ref[0]);

        // Across every width a window can have: nothing overflows, nothing is shown below its
        // floor, and Modified is either absent or whole. "Cut off mid-value" is the defect this
        // sentence makes impossible, so it is the sentence that is asserted.
        for (float w = 200; w <= 1600; w += 3) {
            const std::vector<float> c = SolveColumns(&rows, w);
            CHECK(sum(c) <= w + 0.51f, "columns overflow a %g-wide list by %g", (double)w,
                  (double)(sum(c) - w));
            CHECK(c[1] == 0 || c[1] == 84, "Size is %g at width %g -- part of a column is not a column",
                  (double)c[1], (double)w);
            CHECK(c[2] == 0 || c[2] == 132, "Modified is %g at width %g", (double)c[2], (double)w);
            CHECK(w >= 600 || c[2] == 0, "Modified is drawn at %g, under its 600 threshold", (double)w);
        }
        CHECK(SolveColumns(&rows, 600)[2] == 132, "Modified appears whole at exactly 600");
        CHECK(SolveColumns(&rows, 599)[2] == 0, "Modified is gone at 599");
    }

    // ---- the cells (C5.2, C1.3) --------------------------------------------------------------
    {
        DirRows rows;
        rows.Open(dir);
        // No worker: this is the FIRST frame, before any lstat has landed. What is known then
        // is the name and that it is a directory, and a directory's size is known with it.
        int folder = -1, file = -1;
        for (int i = 0; i < rows.Count(); i++)
            (rows.Cell(i, 0).text == "Pictures/" ? folder : file) = i;
        CHECK(folder >= 0 && file >= 0, "the fixture has a folder and a file: %d %d", folder, file);
        if (folder >= 0) {
            const CellValue v = rows.Cell(folder, 1);
            CHECK(v.state == CellState::Ready,
                  "a folder's size is known from readdir; it was drawn blank waiting for a stat");
            CHECK(v.text == "\xe2\x80\x94", "a folder's size is an em dash, got \"%s\"",
                  v.text.c_str());
        }
        if (file >= 0)
            CHECK(rows.Cell(file, 1).state == CellState::Pending,
                  "a file's size is not known before its stat lands");

        // And once the worker has run, the file's size and date are there and neither is blank.
        rows.Want(0, rows.Count() - 1);
        rows.StartWorker();
        for (int i = 0; i < 200 && rows.stated() < rows.Count(); i++) usleep(5000);
        rows.Stop();
        if (file >= 0) {
            CHECK(rows.Cell(file, 1).state == CellState::Ready && rows.Cell(file, 1).text == "5 B",
                  "the file's size after the stat: \"%s\"", rows.Cell(file, 1).text.c_str());
            const CellValue m = rows.Cell(file, 2);
            CHECK(m.state == CellState::Ready && m.text.compare(0, 5, "Today") == 0,
                  "a file written now reads \"Today HH:MM\", got \"%s\"", m.text.c_str());
        }
    }

    // ---- the Modified format (C5.3) ----------------------------------------------------------
    //
    // A fixed `now` and a fixed zone, so every branch is reachable and none of them depends on
    // when the test runs.
    {
        struct tm t {};
        t.tm_year = 126; t.tm_mon = 10; t.tm_mday = 7; t.tm_hour = 15; t.tm_min = 30;
        t.tm_isdst = 0;
        const time_t now = timegm(&t);                       // 2026-11-07 15:30 UTC
        auto mk = [](int y, int mo, int d, int h, int mi) {
            struct tm x {};
            x.tm_year = y - 1900; x.tm_mon = mo - 1; x.tm_mday = d; x.tm_hour = h; x.tm_min = mi;
            return timegm(&x);
        };
        struct { time_t when; float width; const char* want; } cases[] = {
            {mk(2026, 11, 7, 12, 56), 132, "Today 12:56"},
            {mk(2026, 11, 7, 0, 0),   132, "Today 00:00"},
            {mk(2026, 11, 6, 9, 14),  132, "Yesterday 09:14"},
            // 23:50 yesterday is 15 hours ago -- under a day, and still not "Today". This is the
            // case a "less than 86,400 seconds" rule gets wrong, and the reason midnight is
            // computed rather than subtracted.
            {mk(2026, 11, 6, 23, 50), 132, "Yesterday 23:50"},
            {mk(2026, 11, 3, 14, 2),  132, "3 Nov 14:02"},
            {mk(2025, 3, 4, 9, 30),   132, "4 Mar 2025"},
            // Between 96 and 119 the time is dropped and the date survives.
            {mk(2026, 11, 7, 12, 56), 96,  "Today"},
            {mk(2026, 11, 6, 9, 14),  96,  "Yesterday"},
            {mk(2026, 11, 3, 14, 2),  96,  "3 Nov"},
            {mk(2025, 3, 4, 9, 30),   96,  "4 Mar 2025"},
        };
        for (const auto& c : cases) {
            const std::string got = when_relative(c.when, c.width, now);
            CHECK(got == c.want, "a %g-wide Modified column wants \"%s\", got \"%s\"",
                  (double)c.width, c.want, got.c_str());
        }
        // The day is not space-padded: " 3 Nov" would put the 1st to the 9th of a month half a
        // character out of line in a right-aligned column.
        CHECK(when_relative(mk(2026, 11, 3, 14, 2), 132, now)[0] == '3',
              "the day of the month is not padded");
    }

    // ---- the bands (C2.1) ---------------------------------------------------------------------
    //
    // Toolbar 44, status bar 26, and the toolbar's 28 px buttons centred inside it. The button
    // height is the one worth asserting: a stack stretches its children to its cross size, so a
    // 28 px button in a 44 px bar is only 28 if something hands the stack 28.
    {
        // Laid out as the window lays it out -- a VStack of toolbar, body, status bar at
        // 960x640 -- and not by placing each band in a box of the size the test wants. A band
        // placed in a 44-tall rect is 44 tall whatever it measured; the question is whether the
        // STACK gives it 44, which is the question the window asks.
        Desc btn = IconButton(Glyph::Back, [] {});
        Desc bar = atlas::Band(HStack({btn, Spacer()}, 0.5f), 44, atlas::BandFill::Chrome,
                               atlas::BandEdge::Bottom, Insets(8, 8));
        State<std::string> sl("13 items"), sr("");
        Desc foot = atlas::Band(atlas::StatusLine(&sl, &sr), 26, atlas::BandFill::Chrome,
                                atlas::BandEdge::Top, Insets(8, 4));
        Desc body = (Spacer()).weight(1);
        Desc root = VStack({bar, body, foot}, 0);
        lay(root, e, Rect{0, 0, 960, 640});
        CHECK(bar->frame.h == 44 && bar->frame.y == 0, "the toolbar is 44 tall at the top, got %g at %g",
              (double)bar->frame.h, (double)bar->frame.y);
        CHECK(foot->frame.h == 26 && foot->frame.y == 614,
              "the status bar is 26 tall at the bottom, got %g at %g", (double)foot->frame.h,
              (double)foot->frame.y);
        CHECK(body->frame.h == 570, "the body takes the remaining 570, got %g",
              (double)body->frame.h);
        CHECK(std::fabs(btn->frame.h - 28) < 0.51f, "a toolbar button is 28 tall, got %g",
              (double)btn->frame.h);
        CHECK(std::fabs(btn->frame.y - 8) < 0.51f, "a 28 px button sits 8 below the bar's top, got %g",
              (double)btn->frame.y);
        CHECK(std::fabs(btn->frame.x - 8) < 0.51f, "the toolbar's end padding is 8, got %g",
              (double)btn->frame.x);

        // The preview pane beside the listing. A side band states its WIDTH and the weighted
        // sibling takes the rest; a band that answered "all of it" starved the list to zero and
        // the preview opened over the whole listing, which is how this check came to exist.
        Desc listing = (Spacer()).weight(2);
        Desc pane = atlas::SideBand(Label("preview"), 280, atlas::BandFill::Content,
                                    atlas::BandEdge::Left, Insets(16, 16));
        Desc beside = HStack({listing, pane}, 0);
        lay(beside, e, Rect{0, 44, 960, 500});
        CHECK(pane->frame.w == 280, "the preview pane is 280 wide, got %g", (double)pane->frame.w);
        CHECK(std::fabs(listing->frame.w - 680) < 0.51f,
              "the listing keeps the other 680, got %g", (double)listing->frame.w);

        // And the list's own two: a 24 px row and a 26 px header at the base size of 13.
        DirRows rows;
        rows.Open(dir);
        State<int> sel(-1);
        Desc list = ListView(&rows, sel);
        lay(list, e, Rect{0, 44, 756, 570});
        CHECK(ListRowHeight(list) == 24, "a details row is 24 at base 13, got %g",
              (double)ListRowHeight(list));
        CHECK(ListHeaderHeight(list) == 26, "the column header is 26, got %g",
              (double)ListHeaderHeight(list));
    }

    // ---- the band draws its fill and its hairline, at both scales ------------------------------
    if (have_font) {
        for (double sc : {1.0, 1.45}) {
            au_surface* s = au_surface_new(200, 60, sc);
            au_clear(s, au_color{0, 0, 0, 255});
            Desc bar = atlas::Band(HStack({Spacer()}, 0.5f), 44, atlas::BandFill::Chrome,
                                   atlas::BandEdge::Bottom, Insets(8, 8));
            lay(bar, e, Rect{0, 0, 200, 44});
            bar->Draw(s, e);
            CHECK(at(s, 100, 20) == rgb(e.surface),
                  "at scale %g the toolbar is not filled with `chrome`: %06X", sc, at(s, 100, 20));
            // The hairline is one LOGICAL pixel, so at 1.45 it lands across two device rows and
            // the sample is a blend of it and the chrome under it. The claim is that the band's
            // last row is the separator and not the fill, which is what near() asks.
            const uint32_t h = at(s, 100, 43);
            auto near = [](uint32_t a, au_color b) {
                return std::abs((int)((a >> 16) & 0xFF) - b.r) < 16 &&
                       std::abs((int)((a >> 8) & 0xFF) - b.g) < 16 &&
                       std::abs((int)(a & 0xFF) - b.b) < 16;
            };
            CHECK(near(h, e.hairline) && !near(h, e.surface),
                  "at scale %g the toolbar's last row is not the hairline: %06X", sc, h);
            CHECK(at(s, 100, 50) != rgb(e.surface),
                  "at scale %g the band painted past its own height", sc);
            au_surface_free(s);
        }
    }

    // ---- the status line's two halves (C2.4) ----------------------------------------------------
    //
    // The rule is not "it looks fine at 960": it is that at EVERY width down to the window's
    // 480 minimum the right half is elided into what the left leaves, and the two never touch.
    // A left text and a right text measured apart is the display-integrity bug this codebase
    // has shipped four times.
    if (have_font) {
        State<std::string> left("12 of 1 204 selected · 9.3 KB");
        State<std::string> right(
            "open a-very-long-file-name-that-will-not-fit-in-the-name-column-at-all.tar.gz");
        for (double sc : {1.0, 1.45}) {
            au_surface* s = au_surface_new(1300, 30, sc);
            Desc line = atlas::StatusLine(&left, &right);
            atlas::StatusLineNode* n = static_cast<atlas::StatusLineNode*>(line.get());
            for (float w = 1280; w >= 460; w -= 1) {
                au_clear(s, au_color{0, 0, 0, 255});
                lay(line, e, Rect{8, 0, w - 16, 26});
                line->Draw(s, e);
                CHECK(n->right_x() >= line->frame.x + n->left_width() + e.unit - 0.51f,
                      "at %g wide and scale %g the status halves overlap: the left ends at %g, "
                      "the right starts at %g",
                      (double)w, sc, (double)(line->frame.x + n->left_width()),
                      (double)n->right_x());
                CHECK(n->right_x() + 0.51f >= line->frame.x,
                      "at %g wide the right half starts outside the bar", (double)w);
                // The RIGHT half is the one that gives. A line that shortened the left to make
                // room would pass every arithmetic check above and still be wrong: the count is
                // the half that is read, and it is the shorter one.
                CHECK(n->left_shown() == left.get(),
                      "at %g wide and scale %g the LEFT half was shortened to \"%s\"", (double)w,
                      sc, n->left_shown().c_str());
                CHECK(!n->right_shown().empty(),
                      "at %g wide the right half was dropped altogether", (double)w);
                // Whole when it fits, elided when it does not -- and never simply dropped.
                const float cap = e.size * 0.85f;
                const float full = au_text_width(e.font, cap, left.get().c_str(), -1) + e.unit +
                                   au_text_width(e.italic, cap, right.get().c_str(), -1);
                if (full <= line->frame.w)
                    CHECK(n->right_shown() == right.get(),
                          "at %g wide the right half fits and was elided anyway", (double)w);
                else
                    // Not fewer BYTES: dropping one character for a three-byte ellipsis makes
                    // the elided string longer. What must shrink is the width on screen.
                    CHECK(n->right_shown() != right.get(),
                          "at %g wide the two halves cannot both fit and the right was not elided",
                          (double)w);
            }
            au_surface_free(s);
        }
    }

    // ---- two states that must not render alike --------------------------------------------------
    //
    // "Failed: ..." is an error and is drawn in `destructive`; the same sentence without the
    // word is not. If those two produced the same pixels the colour would be carrying no
    // information, which is the bug class this repo treats as correctness.
    if (have_font) {
        State<std::string> left("13 items");
        State<std::string> ok("renamed a -> b"), bad("Failed: Permission denied");
        au_surface* a = au_surface_new(400, 26, 1.45);
        au_surface* b = au_surface_new(400, 26, 1.45);
        au_clear(a, au_color{0, 0, 0, 255});
        au_clear(b, au_color{0, 0, 0, 255});
        Desc la = atlas::StatusLine(&left, &ok), lb = atlas::StatusLine(&left, &bad);
        lay(la, e, Rect{0, 0, 400, 26});
        lay(lb, e, Rect{0, 0, 400, 26});
        la->Draw(a, e);
        lb->Draw(b, e);
        bool same = true, bad_is_red = false;
        for (int y = 0; y < au_surface_px_h(a) && same; y++)
            for (int x = 0; x < au_surface_px_w(a); x++)
                if (au_surface_pixels(a)[(size_t)y * au_surface_px_w(a) + x] !=
                    au_surface_pixels(b)[(size_t)y * au_surface_px_w(b) + x]) { same = false; break; }
        for (int y = 0; y < au_surface_px_h(b); y++)
            for (int x = 0; x < au_surface_px_w(b); x++) {
                const uint32_t p = au_surface_pixels(b)[(size_t)y * au_surface_px_w(b) + x] & 0xFFFFFFu;
                if (((p >> 16) & 0xFF) > ((p >> 8) & 0xFF) + 20) bad_is_red = true;
            }
        CHECK(!same, "an error and a plain last action draw the same pixels");
        CHECK(bad_is_red, "an error is not drawn in `destructive`");
        au_surface_free(a);
        au_surface_free(b);
    }

    rm_dir(dir);
    printf("test_atlas_frame: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}

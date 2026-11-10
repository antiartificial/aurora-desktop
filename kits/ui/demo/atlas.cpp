// Atlas -- Aurora's file explorer. First light, on aurora::ui. Stage 1 of docs/aurora-ui.md's build order:
// the window can draw before the listing arrives, and file metadata follows the visible rows.
//
// The measurement this is built around: readdir over 3,000-5,000 entries costs 0.9-1.8 ms, while
// lstat on every entry costs 13-43 ms -- about thirty times as much. Today's demos/browser does
// both synchronously before showing anything, so a large directory spends up to three frames on
// data that is not needed to draw the first screen. Atlas scans names off the window thread and
// requests metadata separately for the rows the list is actually looking at.
//
// ATLAS_DIR=path     where to start (default $HOME)
// ATLAS_SIZE=WxH     the window size (default 960x640, the design's first-run size)
// ATLAS_FRAMES=n     stop after n frames, for scripted runs
// ATLAS_REPORT=1     print the first-frame timing and what the list drew
// AURORA_SURFACE_PATH=file   write this window's surface descriptor (contracts/surface) there
//
// The same descriptor also goes over the bus as surface.publish@v1 when AURORA_BUS_SOCK (or
// $XDG_RUNTIME_DIR/aurora/bus.sock) is reachable, so the shell's relay can see an app that has
// no manifest. The file write stays: it is the fallback the compositor tests read.

#include "../ui.h"
#include "../filebrowse.h"
#include "../surface.h"
#include "atlas_chrome.h"

#include <BusClient.h>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#define _GNU_SOURCE 1
#include <strings.h>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <map>
#include <vector>

using namespace aurora::ui;
using namespace aurora::ui::browse;

// One identity for the window and the surface: a descriptor is matched to a window by app id, and
// before this existed every aurora::ui window called itself org.aurora.interface-kit.
static constexpr const char* kAppId = "org.example.atlas";

int main() {
    // ---- the surface Atlas publishes -------------------------------------------------------------
    //
    // A descriptor is a claim about what the window OFFERS, not a map of where the pixels are.
    // Most of Atlas's verbs have no widget of their own -- open is Enter on the list, rename is F2
    // or a menu item, new folder is Ctrl+Shift+N, move to trash is Delete -- so the toolkit's
    // naming rule ("a node named act:<verb> is an action") is applied to a declaration tree of
    // the command set rather than to the layout tree. These are the verbs the context menu builds
    // and the key hook runs; a name here that no command implements, or a command added without
    // a name here, is the drift this tree must not have, so the two lists are edited together.
    //
    // What is deliberately NOT named: the toolbar's Back / Forward / Up are navigation, and
    // navigation is a location affordance rather than an action on the user's files -- naming
    // them would put three "verbs" in the shell header that only move Atlas's own history. The
    // sidebar, view-mode, sort, hidden-files and preview controls are presentation preferences in
    // the same class: they change what Atlas draws, not what it does to anything a person owns,
    // and the contract has no way to say "this action is a toggle with state".
    //
    // Effects are Atlas's own classification, the one its context menu already uses (decision
    // 0009): open and copy-path observe (read); rename, new-folder and move-to-trash change the
    // filesystem (write). Trash is destructive in the menu's words, and the contract has three
    // effects with destructive mapping onto write -- which is the word published.
    //
    // Grants are the caller's claim and Atlas makes none: it is the session's own file manager,
    // not a manifest-composed app, and declaring "path:/" would be an access claim the controller
    // cannot police. The contract allows an empty list, and empty is the honest claim.
    Desc surface_tree = VStack({
        Label("Open").name("act:open=Open#read"),
        Label("Copy path").name("act:copy-path=Copy path#read"),
        Label("Rename").name("act:rename=Rename#write"),
        Label("New folder").name("act:new-folder=New folder#write"),
        Label("Move to trash").name("act:move-to-trash=Move to trash#write"),
    });

    // ---- who draws the chrome -------------------------------------------------------------------
    //
    // Atlas has a header band of its own (the 44 px toolbar below) and the shell draws a header
    // band from this descriptor, so a window that publishes AND draws its own chrome shows two.
    // shell_chrome is the app saying "the shell's band is mine; I will not draw one", and it is a
    // field of the descriptor rather than a command-line switch because it describes THIS window's
    // surface -- the same app can publish a chrome-less full-bleed surface and a chromed one.
    //
    // What the shell's band carries is the descriptor: app, title and the five verbs. What is
    // therefore LOST when Atlas stops drawing its toolbar is everything else that row held -- the
    // filter field, the view menu (list/icons, sort, dotfiles), the preview toggle, the sidebar
    // toggle, and the visible Back / Forward / Up buttons. Navigation is not lost, only its
    // buttons: Alt+Left, Alt+Right, Alt+Up, Backspace, Ctrl+F and the folder list itself still
    // work, because those are key hooks and list behaviour rather than toolbar widgets. The
    // sidebar toggle and the view/sort controls have no key, so with the shell drawing the chrome
    // they are genuinely gone until a header is built that can carry them as actions -- the
    // contract cannot express a toggle with state today, which is why they are not verbs.
    //
    // ATLAS_LOCAL_CHROME=1 publishes the same surface with shell_chrome false and draws the full
    // toolbar again, which is both the restore path and the way to compare the two frames.
    SurfaceOpts surface_opts;
    surface_opts.shell_chrome = getenv("ATLAS_LOCAL_CHROME") == nullptr;

    // AURORA_SURFACE_PATH says where the shell reads this window's surface. SurfaceJson owns the
    // bytes -- actions sorted by id, grants sorted, the escaping encoding/json uses -- so nothing
    // here reformats the result; a post-processing step would be a second encoder to keep in step.
    //
    // Published once, before the window exists and before anything is read, because every field is
    // about the app and its command set and none about the directory being shown: navigating does
    // not change the descriptor and must not rewrite it. The write is temp + rename, so a shell
    // watching the path sees one whole document and never half of one.
    //
    // The bytes are built even when no path is set, because the bus publish below carries the SAME
    // document: two encodings of one descriptor would be two claims about one app, and the drift
    // between them would only show up in a header nobody could explain.
    std::string surface_bytes, surface_why;
    const bool surface_ok =
        SurfaceJson(surface_tree, kAppId, "Atlas", {}, surface_opts, &surface_bytes, &surface_why);
    if (!surface_ok) fprintf(stderr, "atlas: surface: %s\n", surface_why.c_str());

    if (const char* path = getenv("AURORA_SURFACE_PATH"); surface_ok && path && *path) {
        const std::string tmp = std::string(path) + ".tmp";
        FILE* f = fopen(tmp.c_str(), "wb");
        if (!f) {
            fprintf(stderr, "atlas: cannot publish the surface: %s: %s\n", tmp.c_str(),
                    strerror(errno));
        } else {
            const size_t n = fwrite(surface_bytes.data(), 1, surface_bytes.size(), f);
            const bool closed = fclose(f) == 0;
            if (n != surface_bytes.size() || !closed || rename(tmp.c_str(), path) != 0) {
                fprintf(stderr, "atlas: cannot publish the surface: %s: %s\n", path,
                        strerror(errno));
                unlink(tmp.c_str());
            }
        }
    }

    // ---- the bus, and the same descriptor on it -----------------------------------------------
    //
    // Declared up here rather than beside the plumber for two reasons: it must outlive the window,
    // because the nodes' callbacks call it during Run(), and the descriptor has to be announced
    // before the first frame so the shell's relay has it by the time the window maps.
    //
    // surface.publish@v1 is the channel for an app with no manifest. The controller builds a
    // descriptor from a manifest with registry.describe@v1, and Atlas has none -- so Atlas states
    // its own, once, for the location-independent command set above.
    //
    // The payload is the canonical bytes re-parsed, not fields rebuilt by hand: the bus and the
    // file then carry one document, and the controller validates and re-canonicalises it on its
    // side anyway (contracts/surface, publish.go).
    //
    // A failure here is reported and survived. The file publish is untouched and still the path
    // the compositor tests read, and an app that refused to open because a relay was down would
    // be trading a working window for a missing header.
    BusClient bus;
    const bool bus_up = bus.Connect() == B_OK;
    if (!bus_up) {
        fprintf(stderr, "atlas: no bus; the menu offers local actions only\n");
    } else if (surface_ok) {
        Json descriptor;
        std::string parse_why;
        if (!Json::Parse(surface_bytes, &descriptor, &parse_why)) {
            // SurfaceJson emits JSON, so this is unreachable; naming it beats sending null.
            fprintf(stderr, "atlas: surface: cannot re-read the descriptor for the bus: %s\n",
                    parse_why.c_str());
        } else {
            Json payload = Json::MakeObject();
            payload.set("surface", descriptor);
            BusEnvelope req;
            req.kind = "request";
            req.to = "registry";        // what controllerd registers as; not its app id
            req.verb = "surface.publish@v1";
            req.payload = std::move(payload);
            BusEnvelope rep;
            // 2 s, the menu's budget. A relay that has not answered by then is a header that can
            // wait for the next start; startup must not stall on one.
            const status_t rc = bus.Call(req, &rep, 2000000);
            if (rc != B_OK) {
                const std::string why = rep.payload.getString("message", "");
                fprintf(stderr, "atlas: surface: the bus did not take the descriptor (%d)%s%s\n",
                        (int)rc, why.empty() ? "" : ": ", why.c_str());
            } else if (getenv("AURORA_UI_TRACE")) {
                fprintf(stderr, "atlas: surface.publish@v1 ok (%zu bytes)\n",
                        surface_bytes.size());
            }
        }
    }

    const char* d = getenv("ATLAS_DIR");
    std::string dir = d && *d ? d : (getenv("HOME") ? getenv("HOME") : "/");

    DirRows rows;
    double readdir_ms = 0;

    // 960x640 is the design's first-run size (section 2.1), and it is a measured number rather
    // than a round one: it is what puts 24 rows of 24 px on screen with the 44 px toolbar, the
    // 26 px header and the 26 px status bar, which is the density the whole spec is derived
    // from. The 640x420 this opened at before showed eleven.
    int win_w = 960, win_h = 640;
    if (const char* sz = getenv("ATLAS_SIZE")) {
        int a = 0, b = 0;
        if (sscanf(sz, "%dx%d", &a, &b) == 2 && a >= 480 && b >= 320) { win_w = a; win_h = b; }
    }
    Window w("Atlas", win_w, win_h);
    w.SetAppId(kAppId);   // the shell matches this app's surface descriptor by it
    if (!w.ok()) {
        fprintf(stderr, "atlas: no Wayland compositor reachable\n");
        return 2;
    }

    // Counts, written the way section 6.3 writes them: thousands grouped with a THIN SPACE
    // (U+2009) rather than a comma or a full space, because a comma is a decimal point in half
    // of Europe and a full space breaks the number in two when the line wraps.
    auto grouped = [](long long n) {
        std::string d = std::to_string(n), out;
        for (size_t i = 0; i < d.size(); i++) {
            if (i && (d.size() - i) % 3 == 0) out += "\u2009";
            out += d[i];
        }
        return out;
    };

    State<int> selected(-1);
    State<std::string> path(dir);
    // The sidebar. `place` is the tree's selected id and the split's ratio is a State for the
    // reason the widget takes one: it is a setting, and it belongs to whatever the app persists.
    PlacesTree places(getenv("HOME") ? getenv("HOME") : "/");
    State<std::string> place(dir);
    // The sidebar is 200 wide by the design and the split takes a RATIO, so the ratio is the one
    // that makes it 200 at the size the window opened at. It is the honest approximation of a
    // fixed-width pane with a draggable divider: growing the window grows the sidebar with it,
    // which keeps it inside the design's 160..360 band at every size Atlas opens at but is not
    // the same thing as a floor and a ceiling. Closing that gap means HSplit taking a width
    // rather than a ratio, which is a change to the toolkit and not to this file.
    State<float> sidebar(200.0f / (float)(win_w - 4));   // the split divides what is left after its 4 px divider
    Desc tree;                     // built below; `go` reveals into it, so it is named first
    bool revealing = false;         // the tree selecting a folder calls go, which reveals: once
    std::vector<std::string> history, forward;
    State<std::string> status(grouped(rows.Count()) + " items");
    State<std::string> filter("");
    // The filter field is now permanently in the toolbar (section 2.1), so there is no bar to
    // open: this records only whether the field is HOLDING something, which is what the report
    // line and the status text mean by it.
    State<bool> filter_open(false);
    // What the three navigation buttons may do. A disabled button stays visible with its glyph
    // in the tertiary ink (6.9): the absence is shown, not hidden, so the toolbar does not
    // change shape as you walk a tree.
    State<bool> can_back(false), can_fwd(false);
    // "Up" is not a cell of its own: it is path != "/". Derived says that once, so navigating
    // cannot forget to update it -- the bug the manual set() at every navigation was waiting for.
    Derived<bool> can_up([](const std::string& p) { return p != "/"; }, path);
    // The location bar: Ctrl+L, or a click past the last breadcrumb segment. Separate from the
    // filter because they mean opposite things -- one narrows what you are looking at, the other
    // leaves for somewhere else -- and a single box that did both would have to guess which.
    State<std::string> path_text("");
    State<bool> path_edit(false);
    // Dotfiles. Off by default, as every file manager has it, and remembered only for the
    // session: a hidden-files toggle that persisted would surprise someone who turned it on to
    // look at one thing.
    State<bool> show_hidden(false);
    path_text.bind(&w);
    path_edit.bind(&w);
    show_hidden.bind(&w);
    status.bind(&w);
    filter.bind(&w);
    filter_open.bind(&w);
    path.bind(&w);
    selected.bind(&w);          // the list/icon cursor cell
    can_back.bind(&w);
    can_fwd.bind(&w);

    // The filter narrows as you type. It is not a search box and it does not open a mode: it is
    // one of the three distinct things docs/aurora-ui.md separates -- type-ahead moves the
    // selection, the filter narrows the listing, and a query opens its own window.
    auto refilter = [&](const std::string& f) {
        rows.SetFilter(f);
        selected.set(-1);
        status.set(f.empty() ? grouped(rows.Count()) + " items"
                             : grouped(rows.Count()) + " of " + grouped(rows.Total()) +
                                   " match \"" + f + "\"");
    };

    // `/` opens the filter and focuses it; Escape clears it, closes it, and gives the keyboard
    // back to the list. The bar is revealed rather than always present, which is what the
    // transition is for and also what keeps the chrome out of the way when it is not in use.
    auto close_filter = [&] {
        filter.set("");
        refilter("");
        filter_open.set(false);
        w.FocusNamed("files");
    };

    // Navigation. A directory's name comes back from readdir with a trailing slash (the list
    // appends it), so entering one is: strip the slash, join, re-open. The row source bumps its
    // generation on Open, which is what cancels the previous directory's outstanding lstats --
    // no token to forget to check.
    // Resolve "." and ".." and collapse repeated slashes, so a path typed or assembled by hand
    // is the same string as one navigated to. Without this /usr/bin/.. and /usr are different
    // places as far as the breadcrumb and the history are concerned.
    auto normalise = [](std::string p) {
        if (p.empty()) return std::string("/");
        std::vector<std::string> out;
        size_t i = 0;
        while (i < p.size()) {
            while (i < p.size() && p[i] == '/') i++;
            const size_t j = p.find('/', i);
            const std::string part =
                p.substr(i, j == std::string::npos ? std::string::npos : j - i);
            if (part == "..") { if (!out.empty()) out.pop_back(); }
            else if (!part.empty() && part != ".") out.push_back(part);
            if (j == std::string::npos) break;
            i = j;
        }
        std::string r;
        for (const std::string& seg : out) r += "/" + seg;
        return r.empty() ? std::string("/") : r;
    };

    enum class Navigation { Open, Back, Forward, Refresh };
    Navigation pending_navigation = Navigation::Refresh;
    std::function<void()> after_refresh, reset_selection, restore_selection;
    DirectoryReader reader([&](uint64_t generation, DirectoryScan result) {
        auto scan = std::make_shared<DirectoryScan>(std::move(result));
        w.Defer([&, generation, scan] {
            if (!reader.IsCurrent(generation)) return;
            const Navigation navigation = pending_navigation;
            pending_navigation = Navigation::Refresh;
            auto done = std::move(after_refresh);
            after_refresh = {};
            const std::string to = scan->path;
            if (scan->error != 0) {
                status.set("Cannot open " + to + ": " + strerror(scan->error));
            } else {
                if (navigation == Navigation::Back) {
                    history.pop_back();
                    forward.push_back(path.get());
                } else if (navigation == Navigation::Forward) {
                    forward.pop_back();
                    history.push_back(path.get());
                } else if (navigation == Navigation::Open && to != path.get()) {
                    history.push_back(path.get());
                    forward.clear();
                }
                readdir_ms = scan->elapsed_ms;
                rows.Commit(std::move(*scan));
                path.set(to);
                if (navigation == Navigation::Refresh) restore_selection();
                else reset_selection();
                status.set(grouped(rows.Count()) + " items");
                if (done) done();
            }
            // Restore the highlight on failure, or follow the newly committed path on success.
            if (tree && navigation != Navigation::Refresh && !revealing) {
                revealing = true;
                RevealInTree(tree, path.get());
                revealing = false;
            }
            can_back.set(!history.empty());
            can_fwd.set(!forward.empty());
            w.Invalidate();
        });
    });
    auto request = [&](const std::string& to, Navigation navigation) {
        after_refresh = {};
        pending_navigation = navigation;
        status.set("Loading " + to + "…");
        reader.Request(to);
    };
    auto go = [&](const std::string& raw) {
        const std::string to = normalise(raw);
        if (!to.empty()) request(to, Navigation::Open);
    };
    auto refresh = [&](std::function<void()> done = {}) {
        // A file operation in the visible folder must not supersede pending navigation.
        if (pending_navigation != Navigation::Refresh) return;
        request(path.get(), Navigation::Refresh);
        after_refresh = std::move(done);
    };
    auto parent_of = [](const std::string& p) {
        if (p == "/" || p.empty()) return std::string("/");
        const size_t i = p.find_last_of('/');
        if (i == std::string::npos) return std::string("/");
        return i == 0 ? std::string("/") : p.substr(0, i);
    };

    // The context menu. Its shape is the plumber's (decision 0009): the default first and bold,
    // effects marked, destructive behind a separator, and a disabled item left visible with its
    // reason. The verbs come from registry.plumb@v1, so what the menu offers is what an
    // installed app's manifest actually claims -- Atlas does not know what a PNG can have done
    // to it, and should not.
    // Re-apply the dotfile rule and tell everything that counts rows. Selection is dropped
    // rather than remapped: the row a person had selected may not be in the list any more, and
    // keeping an index that now names a different file is how a Delete goes to the wrong place.
    auto apply_hidden = [&] {
        rows.SetShowHidden(show_hidden.get());
        selected.set(-1);
        status.set(grouped(rows.Count()) + " items");
        w.Invalidate();
    };

    // History changes only when the request that used it commits.
    auto go_back = [&] {
        if (!history.empty()) request(history.back(), Navigation::Back);
    };
    auto go_forward = [&] {
        if (!forward.empty()) request(forward.back(), Navigation::Forward);
    };

    // Opening it fills it with where you ARE and selects the lot, so typing replaces and
    // Backspace edits -- which is what makes it useful both for jumping somewhere unrelated and
    // for trimming a path by a segment.
    auto open_path_bar = [&] {
        path_text.set(path.get());
        path_edit.set(true);
        w.FocusNamed("pathbar");
    };

    // ---- the preview pane ----
    //
    // docs/aurora-ui.md section 2: the explorer links NO decoder for image, video, PDF or
    // archive, ever. Decoding an untrusted file is preview@v1 -- effect read, run in a domain
    // holding the file read-only -- and this pane asks for it rather than doing it.
    //
    // Plain text is the exception and it is a real one, not a loophole: rendering bytes with the
    // text stack we already use for filenames involves no parser and no library with a CVE
    // history. It is capped at 256 KiB and 2,000 lines, the caps porpoise uses, and the cap is
    // here because here is where the read happens.
    //
    // Everything else reports Unavailable WITH A REASON, which names the verb as the thing that
    // would supply it. A blank pane would imply the file has nothing to show.
    State<std::string> preview_text("");
    State<std::string> preview_head("");
    preview_text.bind(&w);
    preview_head.bind(&w);
    int preview_row = -1;

    auto looks_like_text = [](const char* buf, size_t n) {
        if (n == 0) return true;
        size_t odd = 0;
        for (size_t i = 0; i < n; i++) {
            const unsigned char c = (unsigned char)buf[i];
            if (c == 0) return false;                       // a NUL settles it
            if (c < 0x09 || (c > 0x0d && c < 0x20)) odd++;  // control bytes that are not whitespace
        }
        return odd * 100 < n * 5;    // under 5% odd bytes: a heuristic, and labelled as one
    };

    auto load_preview = [&](int row) {
        preview_row = row;
        if (row < 0) {
            preview_head.set("");
            preview_text.set("");
            return;
        }
        std::string name = rows.Cell(row, 0).text;
        const bool dir = !name.empty() && name.back() == '/';
        if (dir) name.pop_back();
        const std::string base = path.get() == "/" ? "" : path.get();
        const std::string full = base + "/" + name;

        if (dir) {
            preview_head.set(name + "  (directory)");
            preview_text.set("A directory. Enter to open it.");
            return;
        }
        struct stat st;
        const bool ok = lstat(full.c_str(), &st) == 0;
        char head[512];
        snprintf(head, sizeof head, "%s  (%s)", name.c_str(),
                 ok ? human(st.st_size).c_str() : "unreadable");
        preview_head.set(head);

        FILE* f = fopen(full.c_str(), "rb");
        if (!f) {
            preview_text.set(std::string("Unavailable: cannot open (") + strerror(errno) + ")");
            return;
        }
        static const size_t kCap = 256 * 1024;
        std::string buf;
        buf.resize(kCap);
        const size_t n = fread(&buf[0], 1, kCap, f);
        fclose(f);
        buf.resize(n);
        if (!looks_like_text(buf.data(), std::min<size_t>(n, 1024))) {
            preview_text.set(
                "Unavailable: not text.\n\n"
                "Previewing this type needs preview@v1 -- a verb that runs in a domain holding "
                "the file read-only. Atlas links no image, video, PDF or archive decoder, so it "
                "cannot and will not decode this itself.");
            return;
        }
        // 2,000 lines, so a one-line 256 KiB file does not become 20,000 wrapped lines.
        size_t lines = 0, cut = buf.size();
        for (size_t i = 0; i < buf.size(); i++)
            if (buf[i] == '\n' && ++lines >= 2000) { cut = i; break; }
        if (cut < buf.size()) buf.resize(cut);
        if (n == kCap) buf += "\n\n[truncated at 256 KiB]";
        preview_text.set(buf);
    };

    place.bind(&w);
    sidebar.bind(&w);
    tree = (TreeView(&places, place)).name("places");
    places.SetOnChange([&w, &tree] {
        w.Defer([&w, &tree] { TreeInvalidate(w, tree); });
    });
    // Selecting in the sidebar navigates. That is single-click-to-navigate, which is what a
    // sidebar is for and what every explorer does there -- unlike the main pane, where a single
    // click selects and only a double-click opens. The two panes mean different things by a
    // click because the user means different things by them.
    OnTreeSelect(tree, [&](const std::string& id) {
        if (!revealing) go(id);
    });
    OnTreeActivate(tree, [&](const std::string& id) {
        if (!revealing) go(id);
    });

    State<int> view_mode(0); // 0 list, 1 icons, 2 Gallery
    State<bool> preview_open(false);
    State<bool> quicklook_open(false);
    view_mode.bind(&w);
    preview_open.bind(&w);
    quicklook_open.bind(&w);
    auto list = (ListView(&rows, selected)).name("files");
    ListIcons(list);   // a folder should look like a folder, not like a name with a slash
    auto icons = (IconView(&rows, selected)).name("icons");
    auto gallery = (GalleryView(&rows, selected)).name("gallery");
    Derived<bool> list_mode([](int mode) { return mode == 0; }, view_mode);
    Derived<bool> gallery_mode([](int mode) { return mode == 2; }, view_mode);
    std::mutex identity_mutex;
    std::vector<std::string> selected_identities;
    std::string cursor_identity;
    auto remember_selection = [&](const std::vector<int>& chosen) {
        std::vector<std::string> ids;
        for (int row : chosen) {
            const std::string id = rows.Identity(row);
            if (!id.empty()) ids.push_back(id);
        }
        const int cursor = selected.get();
        const std::string cursor_id = rows.Identity(cursor);
        std::lock_guard<std::mutex> lock(identity_mutex);
        selected_identities = std::move(ids);
        cursor_identity = cursor_id;
    };
    restore_selection = [&] {
        std::vector<std::string> ids;
        std::string cursor_id;
        {
            std::lock_guard<std::mutex> lock(identity_mutex);
            ids = selected_identities;
            cursor_id = cursor_identity;
        }
        std::vector<int> restored;
        for (const std::string& id : ids) {
            const int row = rows.RowForIdentity(id);
            if (row >= 0) restored.push_back(row);
        }
        const int cursor = rows.RowForIdentity(cursor_id);
        ListSetSelection(list, restored, cursor);
        IconsSetSelection(icons, restored, cursor);
        GallerySetSelection(gallery, restored, cursor);
    };
    reset_selection = [&] {
        {
            std::lock_guard<std::mutex> lock(identity_mutex);
            selected_identities.clear();
            cursor_identity.clear();
        }
        ListSetCursor(list, -1);
        IconsClearSelection(icons);
        GalleryClearSelection(gallery);
    };
    State<std::string> last_action("");
    last_action.bind(&w);

    // Enter or a double-click enters a directory. A file is handed to the plumber, which is the
    // next piece; for now it is recorded so the demo can show the intent.
    OnListActivate(list, [&](int row) {
        const std::string name = rows.Cell(row, 0).text;
        if (name.empty()) return;
        if (name.back() == '/') {
            const std::string leaf = name.substr(0, name.size() - 1);
            const std::string base = path.get() == "/" ? "" : path.get();
            go(base + "/" + leaf);
        } else {
            last_action.set("open " + name);
        }
    });

    OnIconsActivate(icons, [&](int row) {
        const std::string name = rows.Cell(row, 0).text;
        if (name.empty()) return;
        if (name.back() == '/') {
            const std::string leaf = name.substr(0, name.size() - 1);
            const std::string base = path.get() == "/" ? "" : path.get();
            go(base + "/" + leaf);
        } else {
            last_action.set("open " + name);
        }
    });

    OnGalleryActivate(gallery, [&](int row) {
        const std::string name = rows.Cell(row, 0).text;
        if (name.empty()) return;
        if (name.back() == '/') {
            const std::string leaf = name.substr(0, name.size() - 1);
            const std::string base = path.get() == "/" ? "" : path.get();
            go(base + "/" + leaf);
        } else {
            last_action.set("open " + name);
        }
    });

    // Rename, for real: rename(2) in the current directory. Returning false keeps the field
    // open, which is what a collision or a refusal from the filesystem should do.
    OnListSelect(list, [&](int row) {
        load_preview(row);
        if (getenv("ATLAS_REPORT"))
            printf("ATLAS preview open=%s head=\"%s\" bytes=%zu first=\"%.40s\"\n",
                   preview_open.get() ? "yes" : "no", preview_head.get().c_str(),
                   preview_text.get().size(), preview_text.get().c_str()),
                fflush(stdout);
    });
    // One place decides what the status bar says about a selection, so the two views cannot
    // disagree about it.
    auto report_selection = [&](const std::vector<int>& v) {
        const int n = rows.Count();
        if (v.empty()) {
            status.set(grouped(n) + " items");
            return;
        }
        // "1 of 33 selected \u00b7 4.2 KB", for one row as for several: a count of one is still
        // a count, and a status line that switched sentence shape at two would make the number
        // harder to find than it is to compute.
        off_t total = 0;
        for (int r : v) total += rows.RowSize(r);
        status.set(grouped((long long)v.size()) + " of " + grouped(n) + " selected \u00b7 " +
                   human(total));
    };
    OnIconsSelect(icons, [&](int row) { load_preview(row); });

    // The grid is a drag source and reports its selection, exactly like the list. A view that
    // could only do half of what the other does would make switching views a decision rather
    // than a preference.
    OnIconsDragPaths(icons, [&](int row) -> std::vector<std::string> {
        std::string name = rows.Cell(row, 0).text;
        if (name.empty()) return {};
        if (name.back() == '/') name.pop_back();
        const std::string base = path.get() == "/" ? "" : path.get();
        return {base + "/" + name};
    });
    OnIconsSelectionChanged(icons, [&](const std::vector<int>& v) {
        remember_selection(v);
        report_selection(v);
    });
    OnGallerySelectionChanged(gallery, [&](const std::vector<int>& v) {
        remember_selection(v);
        report_selection(v);
        load_preview(selected.get());
    });

    // The status line says what is selected, because a multi-selection you cannot count is one
    // you cannot trust before pressing Delete.
    OnListSelectionChanged(list, [&](const std::vector<int>& v) {
        remember_selection(v);
        report_selection(v);
    });

    OnListRename(list, [&](int row, const std::string& to) -> bool {
        std::string from = rows.Cell(row, 0).text;
        if (!from.empty() && from.back() == '/') from.pop_back();
        if (to == from) return true;
        if (to.find('/') != std::string::npos) {
            last_action.set("rename refused: a name cannot contain '/'");
            return false;
        }
        const std::string base = path.get() == "/" ? "" : path.get();
        const std::string a = base + "/" + from, b = base + "/" + to;
        // Refuse rather than clobber: renaming onto an existing name would destroy it silently,
        // and rename(2) is happy to do that.
        struct stat st;
        if (lstat(b.c_str(), &st) == 0) {
            last_action.set("rename refused: \"" + to + "\" already exists");
            return false;
        }
        if (rename(a.c_str(), b.c_str()) != 0) {
            last_action.set(std::string("rename failed: ") + strerror(errno));
            return false;
        }
        last_action.set("renamed " + from + " -> " + to);
        refresh();
        return true;
    });

    // ---- deleting, which means the trash ---------------------------------------------------------
    //
    // Delete moves to the XDG trash (~/.local/share/Trash), it does not unlink. A file manager
    // that destroys on one keystroke is one people learn to be frightened of, and "are you
    // sure?" is a worse answer than "it is in the trash": a confirmation interrupts every
    // deletion to guard against the rare wrong one, while the trash costs nothing and undoes
    // all of them.
    //
    // The .trashinfo file is what makes it RECOVERABLE rather than merely hidden -- it records
    // where the file came from, and without it a restore has nowhere to go. It is written
    // BEFORE the move, so a crash in between leaves an orphaned info file (harmless) rather
    // than a trashed file nobody can put back.
    auto trash_dir = [&]() -> std::string {
        const char* data = getenv("XDG_DATA_HOME");
        const char* home = getenv("HOME");
        if (data && *data) return std::string(data) + "/Trash";
        return std::string(home ? home : "/tmp") + "/.local/share/Trash";
    };

    auto iso_now = [] {
        const time_t t = time(nullptr);
        struct tm tm {};
        localtime_r(&t, &tm);
        char buf[32];
        strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S", &tm);
        return std::string(buf);
    };

    auto to_trash = [&](const std::vector<std::string>& paths) {
        const std::string base = trash_dir();
        const std::string files = base + "/files", info = base + "/info";
        (void)base;
        int done = 0;
        std::string err;
        for (const std::string& from : paths) {
            const size_t slash = from.find_last_of('/');
            const std::string leaf = slash == std::string::npos ? from : from.substr(slash + 1);
            if (leaf.empty() || leaf == "." || leaf == "..") continue;
            // A real mkdir -p. The first version created only Trash/files/info and assumed
            // their parents existed; with XDG_DATA_HOME pointing somewhere new, creating
            // Trash failed with ENOENT and every delete silently did nothing.
            for (const std::string& d : {files, info}) {
                for (size_t i = 1; i <= d.size(); i++) {
                    if (i < d.size() && d[i] != '/') continue;
                    const std::string part = d.substr(0, i);
                    if (!part.empty() && part != "/") mkdir(part.c_str(), 0700);
                }
            }
            // A name already in the trash does not overwrite what is there. Two files called
            // notes.txt deleted on two days must both be recoverable.
            std::string name = leaf;
            struct stat st;
            for (int n = 1; lstat((files + "/" + name).c_str(), &st) == 0 && n < 10000; n++)
                name = leaf + "." + std::to_string(n);
            const std::string info_path = info + "/" + name + ".trashinfo";
            FILE* f = fopen(info_path.c_str(), "we");
            if (!f) {
                err = std::string("cannot write to the trash: ") + strerror(errno);
                continue;
            }
            fprintf(f, "[Trash Info]\nPath=%s\nDeletionDate=%s\n", from.c_str(), iso_now().c_str());
            fclose(f);
            if (rename(from.c_str(), (files + "/" + name).c_str()) != 0) {
                unlink(info_path.c_str());       // no orphan for a move that did not happen
                err = errno == EXDEV
                          ? std::string("the trash is on another filesystem; that needs a copy, which is a verb")
                          : std::string(strerror(errno));
                continue;
            }
            done++;
        }
        if (done) refresh();
        std::string msg;
        if (done) msg = "moved " + std::to_string(done) + (done == 1 ? " item" : " items") + " to the trash";
        if (!err.empty()) msg += (msg.empty() ? "" : "; ") + ("refused: " + err);
        if (!msg.empty()) last_action.set(msg);
        w.Invalidate();
    };

    // What the current selection is, as paths. One place, because Delete, copy and the context
    // menu must all mean the same thing by "what is selected".
    auto selected_paths = [&]() -> std::vector<std::string> {
        std::vector<std::string> out;
        const std::string base = path.get() == "/" ? "" : path.get();
        std::vector<int> rowsel = ListSelection(list);
        if (rowsel.empty() && view_mode.get() == 1) rowsel = IconsSelection(icons);
        if (rowsel.empty() && view_mode.get() == 2) rowsel = GallerySelection(gallery);
        if (rowsel.empty() && selected.get() >= 0) rowsel.push_back(selected.get());
        for (int r : rowsel) {
            std::string n = rows.Cell(r, 0).text;
            if (n.empty()) continue;
            if (n.back() == '/') n.pop_back();
            out.push_back(base + "/" + n);
        }
        return out;
    };

    // A new folder, named by typing rather than by a dialog: it is created as "New Folder" and
    // the list opens its rename field on it, so the keystrokes go straight into the name. A
    // modal asking for a name before the thing exists is a step people have to read.
    auto new_folder = [&] {
        const std::string base = path.get() == "/" ? "" : path.get();
        std::string name = "New Folder";
        struct stat st;
        for (int n = 2; lstat((base + "/" + name).c_str(), &st) == 0 && n < 1000; n++)
            name = "New Folder " + std::to_string(n);
        if (mkdir((base + "/" + name).c_str(), 0755) != 0) {
            last_action.set(std::string("could not create a folder: ") + strerror(errno));
            return;
        }
        refresh([&, name] {
            // Find it in the committed listing and open its name for editing.
            for (int i = 0; i < rows.Count(); i++) {
                if (rows.Cell(i, 0).text == name + "/") {
                    selected.set(i);
                    BeginListRename(list, i);
                    break;
                }
            }
        });
        last_action.set("created " + name);
        w.Invalidate();
    };

    // ---- copy, cut and paste ---------------------------------------------------------------------
    //
    // The clipboard holds PATHS, not bytes: that is what text/uri-list is and what every other
    // file manager puts there, so a copy here can be pasted elsewhere and vice versa.
    //
    // A paste copies on a worker thread. Bytes take time proportional to the file, and a file
    // manager that freezes while copying a video is one people kill. Task posts the result to
    // the window thread, where a refresh can be requested safely.
    //
    // Directories are refused rather than copied. A recursive copy needs progress, cancellation
    // and a decision about what to do on a failure half way down a tree -- that is `copy@v1` in
    // a domain, not a keystroke in a widget. Moving one is fine, because a move is a rename.
    struct Pending {
        std::vector<std::string> paths;
        bool cut = false;
    };
    auto clip = std::make_shared<Pending>();

    auto copy_file = [](const std::string& from, const std::string& to) -> std::string {
        const int in = open(from.c_str(), O_RDONLY | O_CLOEXEC);
        if (in < 0) return strerror(errno);
        // O_EXCL: a paste never overwrites. The caller has already picked a free name; if
        // something appeared there since, that is a reason to stop, not to clobber.
        const int out = open(to.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (out < 0) {
            const std::string e = strerror(errno);
            close(in);
            return e;
        }
        char buf[64 * 1024];
        std::string err;
        for (;;) {
            const ssize_t n = read(in, buf, sizeof buf);
            if (n == 0) break;
            if (n < 0) { err = strerror(errno); break; }
            for (ssize_t off = 0; off < n;) {
                const ssize_t w = write(out, buf + off, (size_t)(n - off));
                if (w <= 0) { err = strerror(errno); break; }
                off += w;
            }
            if (!err.empty()) break;
        }
        close(in);
        close(out);
        if (!err.empty()) unlink(to.c_str());   // no half-written file left behind
        return err;
    };

    auto paste_into = [&, clip, copy_file](const std::string& dest_dir) {
        if (clip->paths.empty()) {
            last_action.set("nothing to paste");
            return;
        }
        const std::vector<std::string> src = clip->paths;
        const bool cut = clip->cut;
        if (cut) clip->paths.clear();           // a cut pastes once
        Task(w, [src, cut, dest_dir, copy_file] {
            int done = 0;
            std::string err;
            for (const std::string& from : src) {
                const size_t slash = from.find_last_of('/');
                const std::string leaf = slash == std::string::npos ? from : from.substr(slash + 1);
                if (leaf.empty()) continue;
                // A CUT pasted into the folder it came from is nothing at all. Checked before
                // the collision rename below, or the file collides with ITSELF and gets moved
                // to "source copy 2.txt" -- which is what the first version did: cut, paste in
                // place, and the file quietly acquired a new name.
                //
                // A COPY in the same folder is different and is meant to duplicate.
                if (cut && from == dest_dir + "/" + leaf) continue;
                // Never overwrite. "notes.txt" pasted beside itself becomes "notes copy.txt",
                // which is what a person means by pasting into the folder they copied from.
                std::string name = leaf;
                struct stat st;
                if (lstat((dest_dir + "/" + name).c_str(), &st) == 0) {
                    const size_t dot = leaf.find_last_of('.');
                    const std::string stem = dot == std::string::npos || dot == 0 ? leaf : leaf.substr(0, dot);
                    const std::string ext = dot == std::string::npos || dot == 0 ? "" : leaf.substr(dot);
                    name = stem + " copy" + ext;
                    for (int n = 2; lstat((dest_dir + "/" + name).c_str(), &st) == 0 && n < 1000; n++)
                        name = stem + " copy " + std::to_string(n) + ext;
                }
                const std::string to = dest_dir + "/" + name;
                if (from == to) continue;
                if (cut) {
                    if (rename(from.c_str(), to.c_str()) != 0) {
                        err = errno == EXDEV ? "that is a different filesystem; a move across one is a verb"
                                             : strerror(errno);
                        continue;
                    }
                    done++;
                    continue;
                }
                struct stat sf;
                if (lstat(from.c_str(), &sf) == 0 && S_ISDIR(sf.st_mode)) {
                    err = "copying a folder is copy@v1, not a keystroke";
                    continue;
                }
                const std::string e = copy_file(from, to);
                if (!e.empty()) { err = e; continue; }
                done++;
            }
            std::string msg;
            if (done) msg = (cut ? "moved " : "copied ") + std::to_string(done) + (done == 1 ? " item" : " items");
            if (!err.empty()) msg += (msg.empty() ? "" : "; ") + ("refused: " + err);
            return std::pair{done, std::move(msg)};
        }, [&](std::pair<int, std::string> result) {
            last_action.set(result.second.empty() ? "nothing to paste" : result.second);
            if (result.first) refresh();
        });
    };

    // ---- dragging files ------------------------------------------------------------------------
    //
    // A drag inside Atlas MOVES, by rename(2). It is deliberately not a copy and deliberately
    // not a cross-filesystem move: rename within one filesystem is atomic and instant, and the
    // moment a move has to read and rewrite bytes it is a long-running operation that wants
    // progress, cancellation and a verb to run it in -- which is `move@v1` in a domain, not a
    // drop handler in a widget. EXDEV therefore says so instead of pretending.
    //
    // Nothing here overwrites. rename(2) is happy to clobber the destination, and a file manager
    // that silently destroyed a file because two folders had one with the same name would be the
    // worst bug in this program.
    auto move_into = [&](const std::string& dest_dir, const std::vector<std::string>& paths) {
        int moved = 0;
        std::string err;
        for (const std::string& from : paths) {
            const size_t slash = from.find_last_of('/');
            const std::string leaf = slash == std::string::npos ? from : from.substr(slash + 1);
            if (leaf.empty() || leaf == "." || leaf == "..") continue;
            const std::string to = (dest_dir == "/" ? "" : dest_dir) + "/" + leaf;
            if (to == from) continue;                    // dropped where it already is
            // Into itself, or into its own subtree: rename(2) returns EINVAL for this, but the
            // message it produces is not one anybody can act on.
            if (dest_dir == from || dest_dir.compare(0, from.size() + 1, from + "/") == 0) {
                err = "a folder cannot be moved into itself";
                continue;
            }
            struct stat st;
            if (lstat(to.c_str(), &st) == 0) {
                err = "\"" + leaf + "\" already exists there";
                continue;
            }
            if (rename(from.c_str(), to.c_str()) != 0) {
                err = errno == EXDEV
                          ? std::string("that is a different filesystem; a copy is move@v1, not a drag")
                          : std::string(strerror(errno));
                continue;
            }
            moved++;
        }
        if (moved) refresh();
        // Both halves are reported. "3 moved, 1 refused" is the honest answer to a multi-file
        // drop, and silence about the refusal is how a user loses track of a file.
        std::string msg;
        if (moved) msg = "moved " + std::to_string(moved) + (moved == 1 ? " item" : " items");
        if (!err.empty()) msg += (msg.empty() ? "" : "; ") + ("refused: " + err);
        if (!msg.empty()) last_action.set(msg);
        w.Invalidate();
        return moved > 0;
    };

    // A row is a path. Without this the list is not a drag source at all.
    OnListDragPaths(list, [&](int row) -> std::vector<std::string> {
        std::string name = rows.Cell(row, 0).text;
        if (name.empty()) return {};
        if (name.back() == '/') name.pop_back();
        const std::string base = path.get() == "/" ? "" : path.get();
        return {base + "/" + name};
    });

    // A drop on a FOLDER row moves into it; anywhere else in the list means this directory,
    // which for a drag that started here is a no-op and for one from the sidebar is a move out.
    OnListDrop(list, [&](int row, const DragData& d) {
        std::string dest = path.get();
        if (row >= 0) {
            const std::string name = rows.Cell(row, 0).text;
            if (!name.empty() && name.back() == '/') {
                const std::string base = path.get() == "/" ? "" : path.get();
                dest = base + "/" + name.substr(0, name.size() - 1);
            }
        }
        return move_into(dest, d.paths);
    });

    // The sidebar takes drops too: dragging into a folder you can see but are not inside is
    // most of what dragging is for.
    OnTreeDrop(tree, [&](const std::string& id, const DragData& d) {
        const bool ok = move_into(id, d.paths);
        if (ok) { places.Forget(id); TreeInvalidate(w, tree); }   // its children changed: repaint
        return ok;
    });

    // ---- the real plumber ----
    //
    // The menu's verbs come from registry.plumb@v1: the controller ranks what can be done with a
    // selection and marks each with its effect class (decision 0009). Atlas does not decide what
    // a file can have done to it, and that is the point -- the verbs are whatever apps have
    // declared, the ranking is the plumber's, and the effect is the controller's word.
    //
    // When the bus is not reachable the menu still opens with the operations Atlas can do by
    // itself, and says why the rest are missing. A menu that vanishes because a daemon is down
    // is worse than one that is honest about being short.
    //
    // `bus` and `bus_up` are established at startup, where the surface is published; this menu is
    // one of the two users of that connection.
    auto plumb = [&](const std::string& full) -> std::vector<MenuItem> {
        std::vector<MenuItem> out;
        if (!bus_up) return out;
        BusEnvelope req;
        req.kind = "request";
        req.to = "registry";        // what controllerd registers as; not its app id
        req.verb = "registry.plumb@v1";
        Json sel = Json::MakeObject();
        sel.set("kind", Json::MakeString("path"));
        sel.set("value", Json::MakeString(full));
        Json p = Json::MakeObject();
        p.set("selection", sel);
        req.payload = p;
        BusEnvelope rep;
        // 2 s: a menu must not wait. This runs on the event thread, so a long call stalls
        // input -- which is survivable for a context menu and is why the budget is short.
        const status_t rc = bus.Call(req, &rep, 2000000);
        if (getenv("AURORA_UI_TRACE"))
            fprintf(stderr, "atlas: plumb(%s) rc=%d payload=%s\n", full.c_str(), (int)rc,
                    rep.payload.Dump().substr(0, 200).c_str());
        if (rc != B_OK) return out;
        // Why there are no app verbs, when there are none. The plumber always says; a menu that
        // just stops after the local actions leaves the user guessing whether it is broken.
        if ((!rep.payload.get("candidates") || rep.payload.get("candidates")->items().empty())) {
            const std::string why = rep.payload.getString("reason", "");
            const std::string mime =
                rep.payload.get("selection")
                    ? rep.payload.get("selection")->getString("mime", "")
                    : std::string();
            MenuItem m;
            m.label = mime.empty() ? "No other actions" : ("No actions for " + mime);
            m.note = why;
            m.enabled = false;
            out.push_back(std::move(m));
            return out;
        }
        const Json* cands = rep.payload.get("candidates");
        if (!cands || !cands->isArray()) return out;
        for (const Json& c : cands->items()) {
            const std::string verb = c.getString("verb", "");
            if (verb.empty()) continue;
            const std::string eff = c.getString("effect", "read");
            MenuItem m;
            m.label = c.getString("summary", verb);
            m.note = verb;
            m.effect = eff == "destructive" ? Effect::Destructive
                       : eff == "external"  ? Effect::External
                       : eff == "write"     ? Effect::Write
                                            : Effect::Read;
            const Json* def = c.get("default");
            m.is_default = def && def->asBool();
            m.enabled = true;
            const std::string app = c.getString("app", "");
            m.run = [&, app, verb, full] {
                last_action.set(verb + " on " + full + " (" + app + ")");
            };
            out.push_back(m);
        }
        return out;
    };

    auto show_context_menu = [&](int row, float x, float y) {
        const std::string name = rows.Cell(row, 0).text;
        const bool is_dir = !name.empty() && name.back() == '/';
        std::string leaf = name;
        if (is_dir && !leaf.empty()) leaf.pop_back();
        const std::string base = path.get() == "/" ? "" : path.get();
        const std::string full = base + "/" + leaf;

        // What Atlas can do itself, without asking anyone.
        std::vector<MenuItem> items;
        items.push_back(MenuItem{is_dir ? "Open" : "Open", "Enter", Effect::Read, true, true,
                                 false, [&, row] { w.Defer([&, row] { 
                                     const std::string n2 = rows.Cell(row, 0).text;
                                     if (!n2.empty() && n2.back() == '/') {
                                         const std::string b2 = path.get() == "/" ? "" : path.get();
                                         go(b2 + "/" + n2.substr(0, n2.size() - 1));
                                     } else {
                                         last_action.set("open " + n2);
                                     }
                                 }); }});
        items.push_back(MenuItem{"Copy path", "", Effect::Read, true, false, false,
                                 [&, full] { w.RequestCopy(full); last_action.set("copied path"); }});
        items.push_back(MenuItem{"Rename", "F2", Effect::Write, true, false, false,
                                 [&, row] {
                                     if (view_mode.get() != 0) {
                                         view_mode.set(0);
                                         w.Invalidate();
                                     }
                                     w.Defer([&, row] {
                                         w.FocusNamed("files");
                                         BeginListRename(list, row);
                                     });
                                 }});
        items.push_back(MenuItem{"New folder", "Ctrl+Shift+N", Effect::Write, true, false, false,
                                 [&] { w.Defer([&] { new_folder(); }); }});
        // Destructive, so it goes after a separator -- decision 0009's ordering, and the reason
        // the menu has one. It says "the trash" rather than "Delete" because that is what it
        // does, and a menu that overstates what it will do is one people hesitate over.
        items.push_back(MenuItem::sep());
        items.push_back(MenuItem{"Move to trash", "Delete", Effect::Destructive, true, false, false,
                                 [&, full] { w.Defer([&, full] { to_trash({full}); }); }});

        // And what the plumber offers. Appended, so a daemon being down shortens the menu
        // rather than emptying it.
        for (MenuItem& m : plumb(full)) items.push_back(std::move(m));
        if (!bus_up) {
            MenuItem m;
            m.label = "More actions";
            m.note = "no bus: controller unreachable";
            m.enabled = false;
            items.push_back(std::move(m));
        }
        // Deferred, not called here: this runs on the event thread, which holds the display
        // mutex, and creating the popup's surface would deadlock against it.
        w.Defer([&w, x, y, items = std::move(items)]() mutable {
            w.ShowMenu(x, y, std::move(items), 4000);
        });
    };
    OnListContext(list, show_context_menu);
    OnGalleryContext(gallery, show_context_menu);

    // ---- the frame (docs/atlas-design.md section 2.1) ---------------------------------------
    //
    // Toolbar 44, content, status bar 26, and nothing else at the top level. What this replaces
    // was a 1.35x "Atlas" heading, five word buttons and a checkbox on one row, the breadcrumb
    // on a second row, and two reveal-able field rows under that -- four bands of chrome above
    // the listing, one of which repeated the window title the compositor already draws.
    //
    // The location lives IN the toolbar, and the path field swaps into the same slot with an
    // Either rather than appearing on a row of its own: section 6.10 asks for the swap to be in
    // place with no vertical motion, and a reveal under the toolbar is vertical motion by
    // construction -- everything below it moved by 28 px every time Ctrl+L was pressed.
    State<bool> sidebar_open(true);
    sidebar_open.bind(&w);

    // The view menu's items are built at PRESS time, which is the whole reason MenuButton takes
    // a function: a tick decided when the tree was built shows the state the app started in.
    auto view_items = [&]() -> std::vector<MenuItem> {
        const char* tick = "\xe2\x9c\x93";
        std::vector<MenuItem> it;
        it.push_back(MenuItem{"View as list", view_mode.get() == 0 ? tick : "", Effect::Read, true,
                              false, false, [&] {
                                  view_mode.set(0);
                                  w.Invalidate();
                                  w.FocusNamed("files");
                              }});
        it.push_back(MenuItem{"View as icons", view_mode.get() == 1 ? tick : "", Effect::Read, true,
                              false, false, [&] {
                                  view_mode.set(1);
                                  w.Invalidate();
                                  w.FocusNamed("icons");
                              }});
        it.push_back(MenuItem{"View as Gallery", view_mode.get() == 2 ? tick : "", Effect::Read, true,
                              false, false, [&] {
                                  view_mode.set(2);
                                  w.Invalidate();
                                  w.FocusNamed("gallery");
                              }});
        it.push_back(MenuItem::sep());
        const char* names[3] = {"Sort by name", "Sort by size", "Sort by date"};
        for (int c = 0; c < 3; c++)
            it.push_back(MenuItem{names[c], rows.SortColumn() == c ? tick : "", Effect::Read,
                                  true, false, false, [&, c] {
                                      rows.Sort(c, rows.SortColumn() == c ? !rows.SortAscending()
                                                                          : true);
                                      restore_selection();
                                      w.Invalidate();
                                  }});
        it.push_back(MenuItem::sep());
        it.push_back(MenuItem{"Show hidden files", show_hidden.get() ? tick : "", Effect::Read,
                              true, false, false, [&] {
                                  show_hidden.set(!show_hidden.get());
                                  apply_hidden();
                              }});
        return it;
    };

    // The listing and the preview, named once because the sidebar toggle holds them in both
    // arms of an Either: with the sidebar open they are the split's second pane, with it closed
    // they are the whole body. Only one arm is ever measured, placed, drawn or walked for focus,
    // which is what makes sharing the subtree between them safe rather than clever.
    Desc body = HStack({
                           (Either(list_mode, list,
                                   Either(gallery_mode, gallery, icons))).weight(2),
                           (Reveal(preview_open,
                                        // 280 wide, the design's default, and STATED: a pane
                                        // that answers "all of it" beside a weighted sibling
                                        // starves the sibling to zero, which is how the preview
                                        // first opened over the listing instead of beside it.
                                        // 16 px padding all round, and a hairline on its left
                                        // edge: the separator between content and preview.
                                        atlas::SideBand(VStack({
                                                            (Label(preview_head)).style(TextStyle{Ratio(1.0f), true}),
                                                            ((TextView(preview_text)).name("preview")).weight(1),
                                                        }, 0.5f),
                                                        280, atlas::BandFill::Content,
                                                        atlas::BandEdge::Left, Insets(16, 16)),
                                        // RevealX: a side pane reveals by WIDTH. A height
                                        // reveal here kept its full width while invisible and
                                        // swallowed the list's hit test.
                                        Transition{Motion::RevealX, 160, Curve::EaseOut})).name("previewpane"),
                       },
                       0);

    // The location, built once and drawn by both chrome owners. It is the one thing in the
    // toolbar that has to survive: the contract publishes verbs, and navigation is deliberately
    // not one of them (contracts/surface/README: Back and Forward change what you are looking
    // at, not what the app does to anything), so a band built from the descriptor has nowhere to
    // put "where am I" and the app must keep drawing it.
    Desc location = (Either(path_edit,
                            (TextField(path_text, nullptr,
                                       [&](const std::string& to) {
                                           path_edit.set(false);
                                           go(to);
                                           w.FocusNamed("files");
                                       },
                                       [&] {
                                           path_edit.set(false);
                                           w.FocusNamed("files");
                                       },
                                       FieldOpts{"go to…", false, 0, true})).name("pathbar"),
                            (Breadcrumb(path,
                                        [&](const std::string& to) { go(to); },
                                        [&] { open_path_bar(); })).name("crumbs"))).name("location");

    // The toolbar's two control clusters, as functions rather than as values: when the shell draws
    // the chrome these nodes must not be built at all. A button that exists and is never placed is
    // a second copy of an affordance the header already offers, and its closure would still hold
    // the window for no reason.
    auto nav_cluster = [&]() -> Desc {
        // Cluster one: the sidebar toggle and the navigation triplet, 4 apart.
        return HStack({
                          IconButton(Glyph::Sidebar,
                                     [&] {
                                         const bool was = sidebar_open.get();
                                         sidebar_open.set(!was);
                                         // A toggle that fires more than once per
                                         // gesture is a bug nobody can diagnose from
                                         // "it flickers". ATLAS_TRACE makes each one
                                         // say when it happened, so a loop reported
                                         // from a live session arrives as a timestamped
                                         // count rather than an impression.
                                         if (getenv("ATLAS_TRACE")) {
                                             static int n = 0;
                                             static auto t0 = std::chrono::steady_clock::now();
                                             const double ms = std::chrono::duration<double, std::milli>(
                                                 std::chrono::steady_clock::now() - t0).count();
                                             fprintf(stderr, "ATLAS sidebar toggle #%d at %.1f ms: %s -> %s\n",
                                                     ++n, ms, was ? "open" : "closed",
                                                     was ? "closed" : "open");
                                             fflush(stderr);
                                         }
                                         w.Invalidate();
                                     }),
                          IconButton(Glyph::Back, [&] { go_back(); }, can_back),
                          IconButton(Glyph::Forward, [&] { go_forward(); }, can_fwd),
                          IconButton(Glyph::Up, [&] { go(parent_of(path.get())); },
                                     can_up),
                      },
                      0.5f);
    };

    // Cluster two: the filter field at its stated 180, the view menu and the preview toggle.
    auto tool_cluster = [&]() -> Desc {
        return HStack({
                          sized((TextField(filter, refilter, nullptr, close_filter,
                                                FieldOpts{"filter files", false, 0, false})).name("filter"),
                                180),
                          MenuButton(Glyph::View, view_items),
                          IconButton(Glyph::Preview,
                                     [&] {
                                         preview_open.set(!preview_open.get());
                                         if (preview_open.get()) load_preview(selected.get());
                                         w.Invalidate();
                                     }),
                      },
                      0.5f);
    };

    // One row, two shapes. With the shell drawing the chrome the band is 36 and holds only the
    // location: the header above it carries the app, the title and the verbs, so a 44 px row of
    // Atlas's own buttons under it would be the doubling this whole path exists to stop. The
    // location stays a row of its own because the alternative -- no path anywhere on screen -- is
    // worse than a slimmer band.
    Desc chrome_row = surface_opts.shell_chrome
                          ? atlas::Band(HStack({location.weight(1)}, 1.5f), 36,
                                        atlas::BandFill::Chrome, atlas::BandEdge::Bottom,
                                        Insets(8, 8))
                          : atlas::Band(HStack({nav_cluster(), location.weight(1), tool_cluster()},
                                               1.5f),
                                        44, atlas::BandFill::Chrome, atlas::BandEdge::Bottom,
                                        Insets(8, 8));

    Desc explorer = VStack({
        chrome_row,
        // The sidebar and the rest. The preview stays a RevealX rather than becoming a second
        // split, and the difference is real: appearing is not resizing.
        (Either(sidebar_open,
                      HSplit(tree, body, sidebar, SplitOpts{20, 40, 0.5f, 3}),
                      body)).weight(1),
        // The status bar, 26 tall with a hairline above: the count on the left and the last
        // action on the right, in one node, because two halves of one line are never drawn
        // without each knowing the other's width.
        atlas::Band((atlas::StatusLine(&status, &last_action)).name("statusline"), 26,
                    atlas::BandFill::Chrome, atlas::BandEdge::Top, Insets(8, 4)),
    }, 0);

    // Quick Look replaces the browsing surface temporarily. The row cursor and its scroll
    // container remain owned by explorer, so closing the preview returns to the same place.
    Desc quicklook = atlas::Band(
        VStack({
            HStack({Label("Quick Look"), Spacer(), Label("Space or Esc to close")}, 1.0f),
            Label(preview_head).style(TextStyle{Ratio(1.0f), true}),
            (TextView(preview_text)).weight(1),
        }, 0.75f),
        0, atlas::BandFill::Chrome, atlas::BandEdge::Bottom, Insets(24, 20));
    Desc quicklook_page = Reveal(quicklook_open, quicklook,
                                 Transition{Motion::Fade, 130, Curve::EaseOut});
    w.SetRoot(Either(quicklook_open, quicklook_page, explorer));

    // Focus the LIST on open, by name. FocusFirst would focus the toolbar's button, because
    // tree order is reading order and the toolbar comes first -- correct for Tab, wrong for
    // "what should the arrow keys talk to". The keyboard should work without a click.
    if (!w.FocusNamed("files")) fprintf(stderr, "atlas: could not focus the file list\n");
    // ATLAS_FOCUS=filter starts in the filter field, so a scripted run can type into it.
    if (const char* f = getenv("ATLAS_FOCUS")) w.FocusNamed(f);

    // ATLAS_OPEN_FILTER=1 opens the bar at startup, so a scripted run can measure the reveal
    // without a key injection race.
    // ATLAS_VIEW=icons starts in the grid, so a scripted run does not depend on hitting a
    // toolbar button by guessed coordinates -- which cost two runs before this existed.
    if (const char* v = getenv("ATLAS_VIEW")) {
        if (!strcmp(v, "icons")) { view_mode.set(1); w.FocusNamed("icons"); }
        else if (!strcmp(v, "gallery")) { view_mode.set(2); w.FocusNamed("gallery"); }
    }
    if (getenv("ATLAS_PREVIEW")) {
        preview_open.set(true);
        load_preview(selected.get());
    }
    if (getenv("ATLAS_OPEN_FILTER")) {
        filter_open.set(true);
        w.FocusNamed("filter");
    }
    // The keys a file manager is expected to have, wherever the focus happens to be. These are
    // the ones Dolphin, Finder and every browser agree on; an explorer that needed the mouse for
    // "go up" would be one people stop using without being able to say why.
    w.SetKeyHook([&](const au_key& k) -> bool {
        if (!k.pressed) return false;
        if (quicklook_open.get()) {
            if (k.evdev == 57 || k.evdev == 1) { // Space or Escape
                quicklook_open.set(false);
                w.FocusNamed(view_mode.get() == 0 ? "files" : view_mode.get() == 1 ? "icons" : "gallery");
                return true;
            }
            return false;
        }
        const bool alt = (k.mods & AU_MOD_ALT) != 0;
        const bool ctrl = (k.mods & AU_MOD_CTRL) != 0;
        if (k.evdev == 57 && !ctrl && !alt && !filter_open.get() && !path_edit.get()) {
            if (selected.get() >= 0) {
                load_preview(selected.get());
                quicklook_open.set(true);
                return true;
            }
        }
        if (alt && k.raw_char == 0x1c) { go_back(); return true; }        // Alt+Left
        if (alt && k.raw_char == 0x1d) { go_forward(); return true; }     // Alt+Right
        if (alt && k.raw_char == 0x1e) { go(parent_of(path.get())); return true; }  // Alt+Up
        // Backspace, and only when Ctrl is NOT held: Ctrl+H types 0x08 on every layout, and a
        // "go up" that fired on the hidden-files shortcut would be baffling.
        if (!ctrl && k.raw_char == 0x08) { go(parent_of(path.get())); return true; }
        if (k.evdev == 63) {                                             // F5
            refresh();
            last_action.set("refreshed");
            return true;
        }
        // A Ctrl shortcut is matched on raw_char, NOT on utf8. utf8 is what the key TYPES with
        // the modifiers applied, so Ctrl+H is 0x08 and Ctrl+A is 0x01; raw_char is the symbol
        // at level 0 of the layout, which is the letter. Matching utf8 means none of these ever
        // fire, which is exactly what happened.
        const uint32_t rc = k.raw_char | 0x20;                           // fold case
        if (ctrl && rc == 'l') {                                         // Ctrl+L: the location
            open_path_bar();
            return true;
        }
        if (ctrl && rc == 'f') {                                         // Ctrl+F: the filter
            filter_open.set(true);
            w.FocusNamed("filter");
            return true;
        }
        if (ctrl && rc == 'h') {                                         // Ctrl+H: dotfiles
            show_hidden.set(!show_hidden.get());
            apply_hidden();
            return true;
        }
        if (ctrl && (k.mods & AU_MOD_SHIFT) && rc == 'n') {               // Ctrl+Shift+N
            new_folder();
            return true;
        }
        if (ctrl && (rc == 'c' || rc == 'x')) {                           // Ctrl+C, Ctrl+X
            const std::vector<std::string> sel = selected_paths();
            if (sel.empty()) return true;
            clip->paths = sel;
            clip->cut = rc == 'x';
            // Also on the system clipboard, so the selection can be pasted into another app.
            w.RequestCopy(DragData::uri_list(sel).bytes);
            last_action.set((clip->cut ? "cut " : "copied ") + std::to_string(sel.size()) +
                            (sel.size() == 1 ? " item" : " items"));
            return true;
        }
        if (ctrl && rc == 'v') {                                          // Ctrl+V
            paste_into(path.get());
            return true;
        }
        // Delete, and Shift+Delete is NOT a shortcut for destroying things here. Everything
        // goes to the trash; a modifier that silently made it permanent would be a trap.
        if (k.evdev == 111) {                                             // KEY_DELETE
            const std::vector<std::string> sel = selected_paths();
            if (getenv("AURORA_UI_TRACE"))
                fprintf(stderr, "atlas: Delete, %zu selected\n", sel.size());
            if (!sel.empty()) to_trash(sel);
            return true;
        }
        return false;
    });

    rows.SetOnChange([&w, &restore_selection] {
        w.Defer([&w, &restore_selection] {
            restore_selection();
            w.Invalidate();
        });
    });
    rows.StartWorker();
    refresh();

    const char* fr = getenv("ATLAS_FRAMES");
    const bool force = getenv("ATLAS_FORCE") != nullptr;
    const char* ms = getenv("ATLAS_MAX_MS");
    w.Run(fr ? atoi(fr) : 0, force, ms ? atoi(ms) : 0);
    places.Stop();
    reader.Stop();
    rows.Stop();

    if (getenv("ATLAS_REPORT")) {
        const Window::Timing t = w.timing();
        printf("ATLAS dir=%s entries=%d readdir_ms=%.2f\n", dir.c_str(), rows.Total(), readdir_ms);
        printf("ATLAS frames=%zu draw_ms p50=%.3f p95=%.3f max=%.3f over_8ms=%zu\n",
               t.frames, t.p50, t.p95, t.max, t.over_8ms);
        printf("ATLAS stated=%d of %d (lstat is demand-driven: only what the list looked at)\n",
               rows.stated(), rows.Total());
        const Window::DamageStats ds = w.damage_stats();
        printf("ATLAS damage full=%zu partial=%zu mean_fraction=%.3f\n",
               ds.full, ds.partial, ds.mean_fraction);
        printf("ATLAS focusables=%zu focused=%s keys_seen=%zu\n", w.focusable_count(),
               w.focus() ? "yes" : "no", w.keys_seen());
        printf("ATLAS filter=\"%s\" matched=%d of %d open=%s\n", filter.get().c_str(),
               rows.Count(), rows.Total(), filter_open.get() ? "yes" : "no");
        printf("ATLAS motion_degraded=%zu\n", w.motion_degraded());
        printf("ATLAS last_action=\"%s\"\n", last_action.get().c_str());
        printf("ATLAS path=%s history=%zu view=%s\n", path.get().c_str(), history.size(),
               view_mode.get() == 0 ? "list" : view_mode.get() == 1 ? "icons" : "gallery");
        printf("ATLAS preview open=%s head=\"%s\" bytes=%zu first=\"%.48s\"\n",
               preview_open.get() ? "yes" : "no", preview_head.get().c_str(),
               preview_text.get().size(), preview_text.get().c_str());
        printf("ATLAS selected=%d name=%s\n", selected.get(),
               selected.get() >= 0 ? rows.Cell(selected.get(), 0).text.c_str() : "(none)");
        fflush(stdout);
    }
    return 0;
}

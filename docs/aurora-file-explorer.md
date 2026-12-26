# Aurora's file explorer: the first client of `aurora::ui`

> Recovered from the leftover worktree `worktree-agent-a71f048279d309bdb` (its commit
> `7c9395a`, a pre-restart WIP snapshot). Paths below were updated to the post-ADR-0003
> layout (`kits/interface/` became `kits/compat/`, `kits/render/` and `kits/ui/`); the
> text is otherwise as written on 2026-11-06.

Written 2026-11-06. A design document for the explorer that `demos/browser`
becomes. It extends `docs/aurora-ui-framework.md` (the toolkit it is built on)
and supersedes `docs/file-navigator-plan.md` where section 1 says so. It
designs; it does not implement. Where a claim is not verified it says so, in
the same four grades as before: *verified* (read in this tree or from the
primary text this session), *abstract* (only an abstract or record), *secondary*
(press, a wiki, a summary), *unreached* (the primary could not be fetched).

Contents: [0 Summary](#0-summary) · [1 Facts](#1-the-facts-this-is-designed-within) ·
[2 The lift list](#2-the-lift-list-what-each-navigator-gives-and-what-is-refused) ·
[3 Authority, and where previewing runs](#3-authority-where-the-explorer-runs-and-where-previewing-runs) ·
[4 Views](#4-the-views) · [5 Transitions](#5-transitions) ·
[6 Preview pane and preview tool](#6-the-preview-pane-and-the-preview-tool) ·
[7 Sorting](#7-sorting) · [8 Searching](#8-searching) · [9 Navigation](#9-navigation) ·
[10 Data model](#10-the-data-model) · [11 The resize flicker](#11-the-resize-flicker-where-the-fix-belongs) ·
[12 Agent-drivable](#12-agent-drivable-as-a-design-goal) ·
[13 Additions to the framework](#13-additions-to-the-framework-and-what-they-cost) ·
[14 Build order](#14-build-order) · [15 Where this is wrong](#15-where-this-is-most-likely-wrong) ·
[16 References](#16-references)

---

## 0. Summary

Eight decisions, in order of weight.

1. **The explorer is the user's hand, so it holds the most reach and the
   least parser.** It is launched in a domain (0022) with the user's home
   as an ambient `read` grant and one small `write` path for its own state,
   and it never decodes a byte of a user's file. Every decoder, image, video,
   PDF, archive, runs as a `preview@v1` verb in a verb domain granted exactly
   one file, and hands back pixels in a format the explorer bounds-checks and
   does not parse. The precedent is not taste: Explorer's preview handlers
   "always run out of process" in a low-integrity surrogate (verified, section
   16), and Quick Look's generators do the same (secondary). Section 3 argues
   it; it is the most security-relevant decision here and the one that makes
   "a file manager that sees everything" tolerable.

2. **No child processes, ever.** Today's browser spawns `aurora` per
   selection (1.7 ms floor, and the binary is not in the domain). The explorer
   speaks to the bus in-process through the same `BusClient` the a11y service
   already uses from a Haiku app (`kits/compat/a11y_bus.cpp`, verified).
   Provenance for a screenful is one batched call. `index.describe@v1 {paths}` now accepts 1–256
   unique clean absolute paths and returns caller-visible latest provenance descriptions, keeping
   unknown results explicit and preserving the newest-writer visibility rule. Its app/verb and
   attestation fields remain controller-published claims, not independently verified facts. Atlas's
   manifest-driven column client and current grant-aware cross-domain visibility are still open;
   the existing index policy only permits the session or the producing domain to see a result.

3. **Three views, one data model.** List (the default), column browser (the
   keyboard view), gallery (the icon view, which ships *after* the preview
   verb exists, because on a desktop its value is thumbnails and a grid of
   identical glyphs is a worse list). Switching is instant and keeps the
   selected item on screen. No morph between views.

4. **Sort on complete data, once, or not at all.** A sort by a column whose
   values are not all known fetches the column (13-43 ms for the whole
   directory, off the window thread), then sorts in one frame as the response
   to the click. Until then the header's arrow is hollow and the order is
   unchanged. A late value never moves a row.

5. **Type-ahead selects, in the status line; the filter bar narrows; a query
   is a folder.** Three different things with three different keys, none a
   dialog. The query folder is *live for files Aurora made* through the
   long-poll that already exists (`index.next@v1`, verified) and says so in
   its status line; it never implies it watches the disk.

6. **Transitions are allowed where nothing is under the pointer and nothing
   changes size.** That leaves: hover and press washes (colour, one frame),
   the preview pane's content fading in over 100 ms, the window-open curve the
   compositor already owns, and the column browser's scroll when a column
   will not fit (the one `move`-curve case 0010 permits). Refused: sliding
   folders, morphing views, animated sort, shimmer, spinners.

7. **The resize flicker is a protocol bug, and the fix belongs between the
   presenter and the server, not in the canvas.** The presenter acks every
   configure the moment it arrives, before anything has drawn at that size;
   the server re-initialises the canvas to white on an event that can land in
   the middle of a client's update; the presenter then copies 19 MB through a
   fresh memfd per frame. Section 11. The canvas fill is a cost, not the
   flicker; fix the ack and the mid-update race first, then the fill.

8. **Agents drive it through the same surface people and tests do.** Every
   view named, every cell a `DrawString`, and one discipline new here: *state
   that matters is drawn as text in the status line*, because 0017's tree
   carries text and not selection. Section 12.

Where this disagrees with `docs/file-navigator-plan.md`: section 1.3. Where
it adds to the framework: section 13, four small things and one Go verb.
Cost: about four weeks after the framework's stages 1-6, with the preview
verb's domain cost as the swing item (section 15).

---

## 1. The facts this is designed within

### 1.1 Measured, from the brief

| | value | consequence |
|---|---|---|
| `readdir`, 3,000-5,000 entries | 0.9-1.8 ms | names are the first frame, on the window thread |
| `lstat` on every entry | 13-43 ms (~30x) | sizes, dates and kinds are demand-driven by the visible range |
| spawning `aurora` | 1.7 ms floor | no child processes; the bus in-process |
| compositor scene, realistic | 1.81 ms p50; six windows 18.4 ms p99 | the explorer is **one** window; only the preview tool is a second surface |
| resize | 19 MB and ~5.4 ms per event at scale 1.45 | section 11 |
| frame watchdog | none | the framework's stage 1 (`AuroraWindow::DispatchMessage` timed) is a prerequisite |

### 1.2 Found in the tree while designing, and not in the brief

- **A domain costs 10-11 ms to enter.** `controller/README.md`: "`domain run`
  of the helper took 11 ms against 10 to 11 ms for `domain run /bin/true`
  (sandbox setup is the whole cost)" (verified). So a preview that runs as a
  verb costs about a frame of setup plus the decode, which is under the
  ~96 ms tap JND for a selection, and it is what makes section 3 affordable.
  Invokes in one domain are serialised; different domains run in parallel
  (verified, same README). Unverified: what a Go image decoder adds inside
  bwrap with `/usr` bound; section 15.
- **Queries already have a live cursor.** `index.run@v1` returns `as_of_seq`;
  `index.next@v1 {name, after, wait_ms}` holds the request up to 25 s and
  answers the moment a matching write lands (`index/service.go`, verified).
  The live-query demo measured "about 1.4 ms from the controller's record
  timestamp to the watcher's" line (`index/README.md`, verified as a claim,
  not re-run). Liveness is a client loop. What is *not* live, and cannot be
  from the index, is anything Aurora did not make.
- **A domain sees only its own files in the index, and gets name-only MIME
  from the plumber.** `index/access.go`'s rule, demonstrated by the live-query
  demo's capability step (verified from the demo's header), and
  `contracts/plumb/README.md`: for a `domain` caller "the filesystem is not
  touched. A path's type comes from its name alone" (verified). An explorer
  launched as 0022 launches every windowed app would show *unknown* for every
  file and the wrong verbs for every renamed one. Section 3 resolves this with
  one new capability class.
- **A verb's `read` result is its stdout; a `write` output is a provenance
  record and an indexed file.** `controller/README.md` (verified). A preview
  cache written through a `write` verb would appear in every `mime: image/*`
  query. Section 6.3 chooses the transport around this.
- **The bus does not cap a reply at a size that matters** (`MaxSegmentBytes`
  256 MiB, `bus/server/server.go`, verified); the log does: replies are kept
  and replayed unless `ephemeral` (0017, verified). A preview's pixels must
  never be a logged reply.
- **Per-launch domains are destroyed at exit** (0022, verified), so the
  explorer's remembered per-folder state cannot live in `/domain/data`. It
  needs one declared `write` path.
- **`BView::DragMessage` is not wired to Wayland**
  (`kits/compat/README.md` section 7, verified). Dragging *out* of the
  explorer is a kit addition; dropping *in* from the host is built (0020).
- **`--test-input` has press, drag and release** (the kitchen sink's slider
  test, verified) and the compositor has resize grabs at the frame's grip
  (`compositor/README.md`, verified). A resize test is therefore drivable
  headless; whether the grip is reachable by `--test-input` at the exact
  coordinates is unverified.
- **Tracker's type-ahead** jumps to the first file whose name starts with the
  typed letters, then to the first containing them, and shows the typed
  characters in the window's corner; a separate *filter* mode, off by
  default, sticks until Escape (Haiku user guide, verified). Tracker's queries
  are "live, i.e. if a file that matches your search criteria appears or
  disappears from your system, this change is reflected in your results in
  real-time" and saved queries are "purged" after seven days by default
  (verified). The explorer keeps the first two, refuses the purge.

### 1.3 Where this supersedes `docs/file-navigator-plan.md`

| the plan said | this document says | why |
|---|---|---|
| stage 3, "glass and the arrival", with `aurora_blur_v1` | not an explorer stage at all | the framework document moved blur to `ext-background-effect-v1` and its promotion to compositor policy; the explorer marks the list and pane `.opaque()` and is finished with it |
| "a navigator with a preview pane is a two-window workload" | one window; the pane is a `BView` | the server lock split matters for the *preview tool*, which is a second surface, not for the pane |
| type-ahead and the column browser at stage 6 | type-ahead at stage 2, column browser at stage 7 | type-ahead is ~50 lines on the list and the highest-leverage speed feature (framework 3.2); the column browser is a second list and waits for the list to be right |
| icon view "not scheduled" | the gallery view, scheduled after the preview verb | its value is thumbnails, which the preview verb produces; a glyph grid is not shipped |
| live queries at stage 7, "the most new machinery" | a client loop at the query stage | the long poll exists; the honest limit is coverage, not liveness |
| provenance by shelling out, batched later | in-process bus client from the first stage; a batch verb before the column exists | 1.7 ms per spawn, and the binary is not in the domain |
| delete as the destructive verb | kept | |
| hang-on-close fixed first | kept, and still open (0022 findings) | the explorer is opened and closed more than any app |

---

## 2. The lift list: what each navigator gives, and what is refused

The filter is the framework's: a mechanism enters because this client needs
it, never to fill a catalogue; and it enters only if it survives the latency
findings and the "nothing moves under the pointer" rule. Six things that feel
right over twenty that are present. Sources are graded; the design claims
nothing about a product that the grade does not support.

### 2.1 Tracker (BeOS, Haiku)

| mechanism | verdict | why, and what it becomes here |
|---|---|---|
| **a query is a kept object**, a file re-run on open, whose window updates live | **take, as the central idea** | `index/query.go` is this already, pointed at provenance. A query is a *location* (section 10.1): it has a breadcrumb, history, view state, a status line saying what it covers and when it last changed. Live through `index.next@v1` for files Aurora made; the status line says exactly that |
| attributes as columns | take the shape, not the storage | BeFS attributes described a file; Aurora's columns describe its *origin* (made by, verb, domain). There is no attribute store and no `ext`/`xattr` index to sort on; the provenance column is the one column no other navigator has |
| type-ahead jumps, typed text shown in the window's corner | **take, verbatim** | prefix first, then substring, in the status line, 1 s reset, never a dialog (section 8.1) |
| type-ahead *filtering* as a separate, sticky mode | take, as the filter bar | off by default there; here it is `/`, sticks until Escape, and is visibly a mode (section 8.2) |
| add-ons: a submenu of code that "can handle the selected file(s)" | **already here, and strictly better** | `registry.plumb@v1` is the add-on menu with what Tracker could not have: a declared effect class per entry, a ranked default, and a verb that runs in a domain granted exactly the selection, never a shell extension loaded into the file manager's own process. This document says so once and builds nothing new for it |
| drag as the verb (move, copy, link by right-drag) | take the gesture, change the meaning | inside the explorer a drop is a verb through the plumber (`move@v1`, `copy@v1`, neither exists yet); *out* of the explorer it is the grant gesture of 0020. Tracker's right-drag menu is kept: a drop with the secondary button pops the plumber's list at the pointer |
| per-folder saved position, size and column layout | take the state, not the window | view, sort, column widths, scroll and selection per location (section 10.5), one window |
| saved queries purged after seven days | **refuse** | a kept object that rots is not kept |

### 2.2 Finder and NeXT Workspace Manager

| mechanism | verdict | why |
|---|---|---|
| **the column browser** (Miller columns; Wikipedia names NeXTSTEP's File Viewer as the origin, secondary) | **take**, as the keyboard view | a path is visible as you descend, and the keyboard never leaves the arrow keys. Each column is one `ListView` over one `Rows`; the last column is the preview pane (section 4.2) |
| **Quick Look**: "a fast, full-size preview of nearly any kind of file without opening the file", on the Space bar (Apple, verified) | **take**, as the preview tool | and take its architecture: the generator runs out of process. Here that is a verb in a domain (section 3) |
| the sidebar | take, as three lists | Places (what the explorer can see), Queries, Shelf. It is the list widget with a one-column template, as the framework says |
| Smart Folders | already here | a saved query by another name; not a separate feature |
| tags | **refuse, for now** | a tag is a predicate the index does not have and a write to a file the explorer must not make. If tags come, they come as a query key and an xattr written by a verb |
| **the Shelf** (NeXT; the user guide was unreachable, Wikipedia confirms only its existence: secondary) | **take, small** | a sidebar list of references that survives navigation: the things you are carrying. It is the natural *source* for a drop into an app (0020) and for a verb over a cross-folder selection. Costs one `Rows` and no new widget (section 9.5) |
| the spatial Finder (Mac OS 9): one window per folder, remembered | take the memory, refuse the explosion | as the plan said |

### 2.3 Explorer (Windows)

| mechanism | verdict | why |
|---|---|---|
| the breadcrumb that is also a path field | **take** | the framework's component; `Cmd+L` or a click on blank space edits it |
| details view | take, as the list | `BColumnListView` if the framework's experiment passes |
| the preview pane | take, with the handler model | "preview handlers always run out of process", "in a low integrity level process for security reasons", in `Prevhost.exe` (verified). Aurora has a stronger container than low IL: a domain |
| the ribbon | **refuse** | the verb list is ranked and typed by the plumber; a second, untyped surface for the same verbs would compete with it, and a ribbon is the hidden-navigation regression with extra chrome |
| the two-level context menu (Windows 11) | refuse | Hick-Hyman and Landauer-Nachbar, as the framework's 3.3 |

### 2.4 Konqueror and Dolphin (KDE)

The handbook pages were unreachable this session; UserBase (secondary)
confirms split windows, "a terminal in the directory you are currently
browsing", an "optional informational panel", and "remote and pseudo-filesystem
file management through KIO".

| mechanism | verdict | why |
|---|---|---|
| the information panel | take, as the pane's top half | stat, kind with its *source* (name or content), provenance with *unknown*. It renders before any decoder runs and is the whole pane for a directory |
| split view, side by side | **refuse as a mode** | two windows plus the Shelf cover the use (carry from A, drop in B) with no source/target state to misread. If this is wrong it is a `Split` of two content views sharing one window and the model already allows it; section 15 |
| **the embedded terminal at the current path** | **refuse now, and say what it would be** | on Aurora "a shell at this path" is a grant question: the terminal is a host process today (0022: invisible to the indicator) and the explorer must not hand it anything. When a terminal can run in a domain, this is a verb, `shell@v1` with effect `write`, over the folder as a powerbox-class grant from the explorer's gesture, shown in the indicator. That is a better feature than F4 and it waits for the terminal, not for the explorer |
| **network-transparent paths** (`sftp://` as a folder) | **refuse** | a path that quietly opens a socket is the thing 0015 exists to prevent. If remote folders come, they come as a *mount verb* with a `host:` object (0018), a Customs grant, a row in the Deskbar's network list, and a location kind of their own with the host in the breadcrumb. Not a URL in a path field |
| the filter bar | take | section 8.2 |

### 2.5 Directory Opus and Total Commander

| mechanism | verdict | why |
|---|---|---|
| dual pane with explicit source and target | refuse as above | |
| **flat view** (the Opus page was a placeholder; the mechanism is as commonly described: secondary) | take later, as a `Rows` source | a recursive walk is a `FlatRows` over `readdir` with a depth and count bound; it is a location kind, not a mode. Scheduled after the list is right; it is the one place a `Rows` has an unknown `Count()` until the walk ends, so it needs the count to grow without the list moving (append-only at the end) |
| filters | take, as the filter bar | |
| batch rename | refuse now | needs a `rename@v1` verb (none exists) and an editor surface. When it comes it is ranger's model (below), not a dialog |

### 2.6 ranger, nnn, Midnight Commander

| mechanism | verdict | why |
|---|---|---|
| keyboard-complete | **take, as the standard** | every action reachable without the pointer is the rule, not a feature (section 9.1). The framework's 3.2 says the expert path has no pointing in it |
| the three-column layout with the preview in the third (ranger README, verified) | take | it is the column browser with the pane as the last column; the same view |
| `bulkrename` "opens a list of selected files in an external editor" and generates a script from the edit (ranger man page, verified) | take the model, later | it is the right shape for batch rename because the edit surface is text, and text is what agents and people both read. It waits for a rename verb |
| single-key verbs (`dd`, `yy`, `pp`) | refuse the keys, keep the speed | a single printable key conflicts with type-ahead, which is the more valuable of the two. Verbs are at the pointer and on `Enter`/`Cmd+Enter`/the menu key; the expert's speed comes from type-ahead plus one chord, not from a modal key language |

### 2.7 What is ours, not borrowed

1. **Provenance as a navigable relation.** Not a column only. The pane's
   "Made by Lumen resize@v1 from `photo.png`" is a link; following it opens a
   *relation location* (`derived-from photo.png`, `used-in photo.png`) whose
   rows are the index's answer and whose breadcrumb says what it is. "What
   made this?" and "what came from this?" become two keystrokes, and the
   history stack carries you back. No other navigator can answer either
   question, and the engine is written (`index.show@v1` returns `versions`,
   `derived_from`, `used_in`; verified).
2. **Authority on the same surface.** Every verb shows its effect class before
   it is chosen; every grant the explorer makes by gesture (a drop, a Shelf
   hand-over, a future folder-to-terminal) is visible in the indicator (0016)
   while it lives. The explorer is the place where the user's authority is
   expressed, so it is the place where authority is shown.
3. **Agent-drivable by construction.** Section 12.

---

## 3. Authority: where the explorer runs, and where previewing runs

### 3.1 The explorer's own authority

0022 puts every windowed app in a domain holding `device:wayland` and what its
manifest declares; `apps/browser/manifest.toml` declares nothing and says why:
"declaring `$HOME` would hand an app the whole home directory, which is the
thing a domain exists to avoid" (verified). That is the right rule for an app.
The explorer is not an app in that sense; it is the surface through which the
user *chooses* what apps get. A file manager with less reach than the user is
one the user routes around with a terminal, which is a host process the
indicator cannot see. So:

- The explorer's manifest declares `~/` as `read` (ambient; consented at
  install; visible in the indicator as a held grant, 0016) and
  `~/.local/state/aurora/files` as `write` (its remembered state and its
  thumbnail cache). Nothing else. No network, as 0022 already guarantees.
- In 0018's terms its handle over the home is `read, enumerate`, never
  `write` or `destroy`. Those rights are not enforced at use sites yet
  (0018 "What follows" 3, verified); today the bind mount is `ro`, which
  enforces the same thing more bluntly.
- Everything that changes a file is a verb through `registry.invoke@v1` with
  its own grant, its own domain, its effect class and, for `destructive`, an
  approval. The explorer never unlinks, renames, copies or writes a user file
  itself. Delete is a destructive verb or it does not exist.
- The explorer needs two things a domain caller does not get today, and both
  are capability classes in 0017's pattern (declared in the manifest, minted
  by the controller for the attested domain at launch, revoked at exit,
  refused when they cannot be enforced):
  - **`index:read`**: the index answers the explorer's domain with the
    *session's* view, not the domain's own. Without it every file is
    *unknown*. Cost: one class in `contracts/manifest`, one mint in
    `controller/internal/invoke/launch.go` beside `ui:read`, one rule in
    `index/access.go` that checks busd's table for a live handle whose minter
    is a session identity. A day.
  - **the plumber sniffs for it**: `registry.plumb@v1` with `kind: path`
    from a domain caller resolves by name only (verified). The explorer can
    sniff the first 512 bytes of a *visible* row itself (it holds `read`; a
    magic-byte comparison is not a decoder) and pass the result as a hint:
    `selection: {kind: "path", value, mime_hint}`; the plumber uses the hint
    when the caller holds `index:read` (the same evidence that it is the
    session's own surface). Cost: a field and a branch in
    `contracts/plumb/resolve.go`. Half a day. Interim without it: two calls
    (`path`, then `mime` with the sniffed type when they disagree).

The alternative, which this document does not pick but which the design
survives: the explorer declares nothing and its Places list *is* its grant
list; each root is picked through the powerbox (0011, compositor-drawn, not
built) and shown in the indicator. Every section below works unchanged with
Places as grants. What changes is the first run: "pick a folder" before the
window has anything to show. If the team refuses `~/` ambient, that is the
fallback, and section 15 records the bet.

### 3.2 Where previewing runs: in a verb domain, never in the explorer

The explorer is now the process with the widest read reach in the session.
That is the argument for what follows, and it is stronger than
defence-in-depth: **the process with the most reach must have the smallest
parser.** A PNG decoder, a video demuxer, a PDF renderer, a zip reader, each
is a parser of attacker-chosen bytes, and each has had memory-safety bugs in
every implementation that has shipped at scale. Inside the explorer, one such
bug reads the whole home directory. Inside a verb domain it reads one file,
which the attacker already wrote.

Aurora has exactly the machinery for this and it is the same machinery for
everything else:

- **`preview@v1` is a verb**, effect `read`, `accepts` the types its app can
  decode, declared by the app that owns the decoder (Lumen for PNG and JPEG
  today; ffmpeg's `poster@v1` already produces a frame from video, effect
  `write`, verified). The explorer asks `registry.verbs@v1` once at start for
  every `preview@v1` and keeps a type-to-app map; no plumb call per preview.
- **The controller grants the one file `ro --exact`** and nothing around it
  (verified: "the output's directory is not granted: siblings ... are neither
  readable nor writable"). The decoder sees `/usr` read-only, its own
  `/domain/*`, and the file. No network. 10-11 ms to get there.
- **The result is pixels in a format the explorer does not parse**: width,
  height, `bgra8`, bytes. The explorer checks `w*h <= cap` and
  `len == w*h*4` and draws with `DrawBitmap`. That is a bounds check, not a
  decoder. A text kind returns UTF-8 text, validated and stripped of control
  and bidi-format characters exactly as the Deskbar strips titles (0021,
  verified), capped at 64 KiB.
- **Transport** (section 6.3): the result is written to a *scratch output*
  the controller creates in the explorer's cache path and grants `rw` to the
  verb domain, with no provenance record and no `provenance.created` event,
  because a `read` verb has none (verified: "for a read verb there is no
  output or provenance"). This is the one controller change previewing needs:
  let a `read` verb receive a single scratch file. Interim, before it exists:
  the pixels come back base64 in `result`, capped at 512x512, and the reply
  must be `ephemeral` or it is in the log forever.
- **The explorer never asks for a preview the user did not look at.** The
  pane previews the selection; the gallery previews the visible range,
  nearest-first, at most two in flight, cached on disk keyed by
  `(path, size, mtime, inode, requested size)`; navigate-away cancels by the
  `Want()` rule. A directory of ten thousand images does not get ten thousand
  domains.

What runs in-process, and why it is acceptable: `readdir`, `lstat`, a
512-byte magic comparison, UTF-8 validation, and the kit's own text shaping of
*our* fonts (HarfBuzz parses font files, which are ours, not the user's
bytes). None of those is a parser of attacker-chosen structure beyond a fixed
header compare.

What this does not claim: that a domain is a perfect sandbox (0022 lists what
`device:wayland` still allows; a preview verb gets no display at all, which is
smaller), nor that the pixel format is a security boundary on its own. It is a
parser removed from the process that can read everything, which is the
property that matters.

The cost is the domain: 10-11 ms plus the decode, serialised per app. For a
selection that is one frame; for a gallery screen of fifty thumbnails it is
half a second to a second the first time and zero from cache. Section 15 says
what happens if the real number is three times that.

---

## 4. The views

All three draw from one `Rows` (section 10) and share selection, sort, filter,
type-ahead, the context menu and the pane. A view is a *renderer and an input
map*, not a data path.

### 4.1 List: the default, and the one that ships first

The details view. Columns, in default order: Name, Kind, Size, Modified, Made
by. Fixed row height from the font (framework rule 5, about 22-23 logical px);
fixed column widths from the remembered state or the defaults; a late value
fills reserved space. `BColumnListView` if the framework's stage 2a experiment
passes, else the framework's `ListView`. Either way the contract is 4.5 of the
framework and section 10 here.

- **Kind** is the sniffed type for rows the worker has reached and the
  name's type before that, and the cell says which: a name-derived kind is
  drawn dimmed; a content-derived kind in full text. A file whose content
  disagrees with its name draws the content kind and a small mark the tooltip
  explains ("named `.jpg`, is PNG"). The verb list follows the content.
- **Made by** is `Prov`: *unknown* in dimmed text when the index has nothing;
  `Lumen resize@v1` when it does. Never blank. Never inferred from a name or a
  path.
- A directory row shows no size (not `0`, not `—`: empty reserved space,
  because a directory has no size to be pending about) and its kind is
  *Folder*.
- Modified is relative under a day ("14:02", "yesterday 09:10") and absolute
  beyond; the column is sortable by the underlying `time_t`, never by the
  text.

### 4.2 Column browser: the keyboard view

Miller columns. Column `k` is a `ListView` over the `DirRows` of the item
selected in column `k-1`; the rightmost column is the preview pane for a file
or the next directory's listing for a folder. Each column is its own `BView`,
which is also what keeps each under 0017's 512-run bound.

- Right arrow enters the selection (a folder opens its column, a file focuses
  the pane); Left arrow returns to the parent column and keeps the selection.
  Up and Down move within a column. Type-ahead works per column.
- Column width is fixed and remembered globally (not per folder: a path must
  not change width as you walk it). The minimum width is chosen so three
  columns fit at the window's minimum width.
- When a new column does not fit, the columns scroll left by one column width
  on 0010's `move` curve (150 ms, M3 standard), the one place this document
  animates content. It is keyboard-driven in the common case; when it is
  pointer-driven the item just clicked moves out from under the pointer, and
  that is a known trade (section 5). Keyboard users are the audience here.
- The pane in the last column is the same `Pane` component as in list view,
  at column width. It never widens a column.

### 4.3 Gallery: the icon view, which waits for thumbnails

Tiles on a fixed grid: tile width and height fixed from the thumbnail size
(128 logical by default; 64 and 256 selectable), name below in up to two lines
with middle ellipsis, kind-glyph behind the thumbnail area until the thumbnail
arrives. The glyph set is a dozen shapes the canvas can draw (folder,
document, image, audio, video, archive, code, unknown) in the theme's dim
colour: it is a *placeholder of reserved size*, not an icon system, and it is
never the thing the view is for.

Ships when `preview@v1` ships (section 14, stage E8), not before. An icon
view whose every tile is the same glyph is a list with less information per
screen and a worse Fitts target. When HVIF icons exist they replace the glyph
set for kinds that have no thumbnail; the tile does not change size.

Thumbnails arrive into reserved space, fading in over 100 ms (section 5): a
tile does not move, and the fade is on a surface the pointer is rarely over.
Hovering a tile shows its full name and kind in the status line, not a
tooltip that hides the neighbour.

### 4.4 Switching

`Cmd+1` list, `Cmd+2` columns, `Cmd+3` gallery; three toggles in the toolbar,
always visible, the active one pressed. Switching is **instant**: the kit has
no compositing layer to cross-fade two views cheaply, a morph is movement by
definition, and the a11y tree would be blind for the duration of either. What
switching preserves is the *subject*: the selected item (or the first visible
if none) is on screen after the switch, in the new view's geometry. The view
is remembered per location; the default for new locations is the list.

---

## 5. Transitions

The ask is "features transitions"; the constraint is the framework's own
findings: 55 ms JND for indirect dragging, 96 ms for a press, nothing moves
when data arrives, no shimmer, no spinner under a second, and 0010's curves
and durations (none over 200 ms; ease-out for input-initiated arrival; M3
`standard` only for visible-to-visible moves). The test for each candidate is
two questions: *is anything under the pointer*, and *does anything change
size or position that was not the thing asked to*. Then the frame cost.

| transition | earns its cost? | rule |
|---|---|---|
| hover and press on a row, a tile, a toolbar button, a breadcrumb segment | **yes**: a colour wash, 100 ms / 50 ms per 0010, one invalidated rect, no movement | the only transition that is under the pointer by design, and it changes colour, not geometry |
| selection highlight | yes, as one frame | instant; a selection that fades in reads as lag at 96 ms JND |
| preview pane content appearing | **yes**: 100 ms linear fade of the image or text into reserved space | the pane is not under the pointer when the pointer is in the list; nothing in the pane moves; the fade is six frames of one `DrawBitmap` with alpha, in the pane's rect only |
| gallery thumbnail arriving | yes, same fade | reserved tile; the glyph fades out as the thumbnail fades in |
| breadcrumb gaining a segment on navigation | **yes, as a wash**: the new segment appears instantly and takes a 100 ms wash | the breadcrumb's earlier segments do not move; the new one is appended in space the elision rule already reserved |
| the preview tool opening and closing | **yes, and it is free**: the compositor's window open (200 ms `enter-emphasised`) and close (150 ms `exit`) | the explorer draws nothing for it |
| the column browser scrolling to fit a new column | **yes, with a trade**: `move` 150 ms, the only M3 `standard` use | keyboard-driven mostly; pointer-driven, the clicked item moves (section 4.2) |
| sidebar section expanding (Queries, Shelf) | yes, keyboard or click on the header: ease-out 140 ms as the Deskbar's rows (0021) | the sections below move, which is the asked-for change; nothing arrives later |
| **navigating into a folder** (slide, zoom, cross-fade) | **no** | names are on screen within one frame of the click; any animation delays that, and a slide moves rows under the pointer. The feedback is the breadcrumb's wash and the list's content |
| **switching views** (morph) | **no** | section 4.4 |
| **sorting** (rows gliding to their new place) | **no** | a sort is a discrete answer; animated reorder under a pointer is the exact thing the rule forbids, and it is the most expensive animation a list can do |
| **late values arriving** (shimmer, pulse, fade-in of a size) | **no** | text appears in reserved space in one frame; 2.2 of the framework |
| **a spinner, progress bar or skeleton** for anything under a second | **no** | a query over a second gets a status-line text with elapsed time |
| window open: opaque to glass | not the explorer's | compositor policy; the explorer marks document surfaces opaque |

The principle underneath, stated once so it can be tested: **a transition
may change colour under the pointer; it may change geometry only where the
pointer is not, and only for the thing the user acted on.** Reduced motion
(`[motion] reduced`) keeps the fades at 100 ms and makes the column scroll
instant; `[motion] enabled = false` makes everything instant.

---

## 6. The preview pane and the preview tool

### 6.1 The pane

A `BView` on the right of the content (or the last column), opaque
(`document` material; text sits on it), minimum 240 logical, collapsible
with `Cmd+Shift+P` (hidden, not squeezed: below its minimum it is not shown,
so a narrow window is a list, never a list with an unreadable pane). Two
halves, fixed heights:

**Top: the information panel.** Rendered from what the explorer already has
or can get without a decoder, and present for every selection in the same
frame as the selection:

```
photo-renamed.jpg
PNG image · named .jpg            <- sniffed kind, with the disagreement
2.4 MiB · modified today 14:02
Made by  Lumen resize@v1          <- a link: opens the derived-from relation
  from   ~/Pictures/photo.png     <- a link: navigates to the file
Domain   lumen-3f2a · 2 indexed writes
Used in  poster.png               <- a link: opens the used-in relation
```

or, for a file the index does not know:

```
Provenance  unknown
The index knows only files whose creation it saw on the bus.
```

(the browser's existing three-state wording, kept; verified in
`demos/browser/README.md`). For a directory: item count once `readdir` has
run, and nothing else. For a multiple selection: count, total size as it
becomes known, and the verbs common to all (section 9.3).

**Bottom: the content.** Reserved rectangle; empty until the preview verb
answers; the image or text fades in. If no `preview@v1` accepts the kind, the
space shows the kind glyph and the text "No preview for *PNG image*" in dim
text, which is a statement about installed apps, not about the file. A
preview that fails says "Preview failed: *reason*" with the verb's last stderr
line (the launcher's own convention), never a stale previous preview.

A selection change cancels the outstanding preview by sequence number (as the
browser already does, verified) and the next request is issued after a 60 ms
hold if the selection is moving with the keyboard: holding Down through fifty
files runs one preview, not fifty, and 60 ms is under the press JND so the
pane does not feel late when the key is released.

### 6.2 The preview tool

Space on a selection opens it: a second window (`B_MODAL_APP_WINDOW_FEEL`
is wrong; it is a plain window the explorer owns, so the compositor gives it
the open curve and a badge), sized to the content area's aspect up to 80% of
the output, content opaque, a one-line footer with the name, kind and
provenance line. Space or Escape closes it; Left and Right move the selection
in the list underneath and the tool follows, requesting each preview at tool
size; Enter opens the file with the default verb and closes the tool. It is
Quick Look's contract (verified) in the kit's terms.

It is the second surface, and the only one: the server's global lock means
the tool and the main window take turns drawing until the lock split lands.
The tool draws once per preview and once per resize, so the contention is
small, and it is measured in stage E6.

Type-ahead and Space: a Space typed within the 1 s type-ahead window extends
the prefix (file names have spaces); outside it, Space is the tool. The status
line shows the prefix while the window is open, so the mode is visible.

### 6.3 The verb and its transport

```toml
# in the app that owns the decoder (Lumen first)
[[verb]]
name = "preview@v1"
summary = "Render a file to pixels at most max_w by max_h, for display only"
effect = "read"
accepts = ["image/png", "image/jpeg"]
input = { max_w = "int", max_h = "int" }
# result (stdout JSON): {"kind":"pixels","w":512,"h":384,"format":"bgra8"}
# pixels in the scratch output; or {"kind":"text","text":"...","truncated":true}
```

Transport, in order of preference, with costs:

1. **Scratch output (the design).** `registry.invoke@v1` gains
   `scratch: true` for a `read` verb: the controller creates one file under
   the caller's declared `write` path (the explorer's cache directory), grants
   it `rw --exact` to the verb domain, and records **no** provenance and
   publishes **no** event. The reply carries the path. The explorer reads
   `w*h*4` bytes after checking the bound. Cost: a branch in the invoke path
   next to the existing output-file code (verified to exist), a test that the
   index never sees it. About a day of controller work. The cache file is the
   thumbnail cache entry; nothing is copied twice.
2. **Base64 in `result` (interim).** Works today with no controller change.
   Cap at 512x512 (1 MiB raw, 1.4 MB encoded). The reply must be marked
   `ephemeral` by the controller or every preview is in the replayed log;
   whether `registry.invoke@v1` replies can be marked so is unverified. Use
   only for the pane, never for the gallery, and only until 1 lands.
3. **A `write` verb with a real output** (refused). Every thumbnail becomes
   an indexed, provenance-bearing file that matches `mime: image/*`; honest,
   and wrong for a cache.

Text kinds (`text/*`, `application/json`, source) need no domain: the
explorer reads the first 64 KiB, validates UTF-8, strips control and format
characters, and draws through the kit. Markdown is drawn as text, not
rendered: a renderer is a parser.

---

## 7. Sorting

Click a column header to sort by it; click again to reverse; the remembered
state keeps the choice per location. Folders first is a separate toggle, on
by default, and not a sort key. The data-model shape is a permutation
(section 10.4). Three rules, each a test:

1. **Sort on complete data, once.** If any row's value in the sort column is
   `Pending`, the click does not sort; it asks the source to fetch the whole
   column (`Want(0, Count()-1)` on that column: 13-43 ms of `lstat` on a
   worker for 5,000 rows, or one batched `index.lookup@v1` for the provenance
   column) and sorts in one frame when the last value lands. The header's
   arrow is drawn hollow while fetching and filled when sorted; the status
   line says "sorting by size…" with elapsed time only past one second. For
   the sizes of directory this tree has measured, the sorted frame lands
   within three frames of the click, which is inside the press JND and is the
   *response to the click*, not a reflow.
2. **A late value never moves a row.** Once sorted, `changed()` for a cell in
   the sort column updates the text in place and does nothing to the order.
   Rows added by a flat walk or a live query (the only sources whose
   `Count()` grows) append at the end in arrival order, under a hairline, and
   the header's arrow goes hollow to say the order is partial; a click
   re-sorts the whole.
3. **Selection is by source row, not view row.** Re-sorting keeps the same
   files selected and scrolls the anchor into view. The framework's experiment
   (its 6.3, "a late value arrives in the sort column") is the test for 2; if
   `BColumnListView` re-sorts on `UpdateRow`, its sort is not used and the
   permutation is applied outside it, or the framework's `ListView` is used.

Sorting by Kind sorts by the sniffed type where known and the name-derived
type otherwise, and sniffing the column (512 bytes per file) is the same
whole-column fetch as rule 1; it is not done for a directory above a bound
(10,000 entries) without the status line saying so.

---

## 8. Searching

Three mechanisms, three keys, none a dialog, each visible as a mode in the
status line when active. They are deliberately not one search box: a box
that sometimes selects, sometimes filters and sometimes runs a query is the
hidden-mode regression of the framework's 3.1.

### 8.1 Type-ahead: select

Typing printable characters, with the list focused, selects the first row
whose name starts with the typed string, case-insensitive; if none, the first
whose name contains it (Tracker's order, verified). The typed string is drawn
in the status line, left, as `→ pho`; it resets 1 s after the last key or on
Escape. The selection scrolls into view by the minimum amount. In the column
browser it applies to the focused column; in the gallery to the tile order.
Backspace within the window edits the string; outside it, Backspace is
"parent" as today. There is no pointing anywhere in this path, which is the
point of it.

### 8.2 The filter bar: narrow

`/` (or `Cmd+F`) opens a one-line field at the bottom of the content area,
in the status line's row; typing narrows the list to rows whose name contains
the text, instantly, from the names the source already has (no I/O). It is a
*view* over the permutation (section 10.4), so sort order and selection
survive; a selected row that the filter hides is kept selected and the
status line says "2 selected (1 hidden by filter)". Escape clears and closes;
the filter is remembered for the location only until the window navigates
away. The field is a `BTextControl`, so it is in the a11y tree as text.
Dolphin's and Opus's filters are this; Tracker's filter mode is this with a
visible field instead of an invisible mode.

Rows are removed from view by a filter, which the "nothing is removed" rule
of the framework's 3.5 forbids for *commands*, not for *data the user asked
to narrow*. The difference is that the user typed the filter.

### 8.3 Queries: a location

`Cmd+Shift+F` opens a new query in the sidebar's Queries section: a small
form with the eight keys of `index/query.go` (title, mime, ext, app, verb,
since, under, derived-from), each a field or a picker (apps and verbs from
`registry.verbs@v1`; `under` defaults to the current location), saved as
`<name>.query` in the queries directory the moment it parses, and opened as
a location. The parse errors `query.go` already produces are shown inline
under the field they name ("no predicate: a query that matches every file is
almost always a mistake"). A query that fails to parse is listed in the
sidebar with its error (as `LoadQueries` returns it, verified), never
dropped.

A query location:

- lists `index.run@v1`'s hits as rows, with the same columns (Made by is
  always known here, by construction);
- long-polls `index.next@v1` while it is on screen and appends new matches at
  the end (section 7, rule 2), with the status line reading
  **"24 files · live for files Aurora makes · updated 3 s ago"**;
- says in the same status line, when the query has a `mime` or `ext`
  predicate, "type by name" because `MIMEOf` is extension-only (verified) and
  a user who just saw the list mark a renamed file must not think the query
  saw it too;
- **never implies it watches the disk.** A file matching `ext: png` that was
  copied in by `cp` is not in the index and not in the query. The status
  line's wording is the promise and the limit, and the pane for any row of a
  query shows the provenance that put it there.

What a query must not do: offer a "search file contents" field (no content
index exists), or show a spinner (a run over the index is milliseconds; the
long poll is silent by design).

---

## 9. Navigation

### 9.1 Keyboard first

The full map, so that "keyboard-complete" is a checklist and not a mood.
Command is Alt, as the kit maps it (verified).

| key | action |
|---|---|
| Up, Down, Home, End, PageUp, PageDown | move selection; Shift extends |
| Left, Right | column browser: parent / enter; list: nothing; gallery: move |
| Enter | folder: enter; file: the plumber's default verb; several: default verb on each if they share one, else the menu |
| Cmd+Enter / Menu key / Shift+F10 | the verb menu at the selection (section 9.3) |
| Backspace, Cmd+Up | parent, selecting the folder you came from (as today) |
| Cmd+Left, Cmd+Right | history back and forward (section 9.2) |
| Cmd+L | edit the path in the breadcrumb; Escape restores |
| Space | preview tool (section 6.2) |
| printable | type-ahead (8.1) |
| `/`, Cmd+F | filter bar (8.2) |
| Cmd+Shift+F | new query (8.3) |
| Cmd+1 / 2 / 3 | list / columns / gallery |
| Cmd+Shift+P | toggle the pane |
| Cmd+S | put the selection on the Shelf (9.5) |
| Tab, Shift+Tab | focus: sidebar → content → pane → filter (if open), round |
| Escape | clear type-ahead, then filter, then selection, in that order; never closes the window |
| Cmd+W, Cmd+Q | close window, quit; no confirmation (Haiku HIG, verified) |

Every action in this table is also reachable by pointer; nothing is
pointer-only or key-only.

### 9.2 History and the breadcrumb

A per-window stack of `Location`s with the selection and scroll offset at
departure. Back restores both. Navigating from the middle of the stack
truncates forward, as every browser does. The breadcrumb shows the location:
for a directory, its segments; for a query, `Queries › images this week`; for
a relation, `Derived from › photo.png`; for the Shelf, `Shelf`. Segments are
flat buttons; a click navigates; a middle click opens the segment in a new
window; a drop on a segment is a verb with that directory as the target
(9.4). Elision at narrow widths keeps the first segment and the last two and
collapses the middle into one `…` segment that pops a menu of the hidden
ones: nothing reflows as the window resizes because the segments that remain
have fixed positions from the left and the right.

### 9.3 The verb menu

The framework's `PopupFromPlumb()` at the pointer: `registry.plumb@v1` for
the selection (with the `mime_hint`), ranked, default first and bold, effect
class marked inline (`read` unmarked; `write` with a pen glyph; `destructive`
after a separator, in the warning colour, with its class as text;
`external` likewise with a globe glyph). Unavailable verbs are dimmed, not
removed. For a multiple selection the menu is the intersection of the
candidate lists; the status line says how many of the selected files each
verb would apply to if they differ. "Open with…" is not a submenu; it is the
list. There is no second level.

Choosing a verb is `registry.invoke@v1` with the file as input; a `write`
verb's output goes beside the input with the verb's output extension, which
the status line reports when it lands ("resize@v1 → photo-800.png", a link),
and which the list shows in reserved space at the end, hairlined, until the
user re-sorts (section 7, rule 2). A `destructive` verb's approval is the
compositor's prompt (0007, 0011); the explorer shows nothing of its own for
it.

### 9.4 Drag and drop

Three cases with three different mechanisms, and only one is built.

- **Into the explorer from the host** (built, 0020 interim): a `text/uri-list`
  drop is withheld from a domain client, so today a host file dropped on the
  explorer is refused and logged. When the grant exists (0020 "The grant",
  steps 1-6), the drop arrives as in-domain paths and is a `copy@v1`/`move@v1`
  verb with the target directory; those verbs do not exist and are the
  explorer's first `write` verbs to ask for.
- **Within the explorer** (kit-internal, no Wayland): dragging a selection
  onto a folder row, a breadcrumb segment, a sidebar place or the Shelf. The
  kit's own `BView::DragMessage` between views of one window works (it is a
  `BMessage`); the drop runs the plumber for `(selection, target)` and the
  default is `move@v1` for same-filesystem, with the secondary button giving
  the menu (Tracker's right-drag, verified). Until the verbs exist, the only
  in-explorer drop target is the Shelf, which needs no verb.
- **Out of the explorer** (not built, and the one that matters): a drag that
  leaves the window must become a `wl_data_source` on the presenter's
  connection carrying `text/uri-list`; the receiving app, if it is in a
  domain, gets the rewritten in-domain path and the grant of 0020. This is
  (a) `DragMessage` → `start_drag` in `present_wl.c` and the server (a kit
  addition, section 13), and (b) 0020's grant, which waits on a controller
  verb that mounts into a running domain. The explorer's design is ready for
  it and does not wait for it: stage E10.

### 9.5 The Shelf

A sidebar list of references the user put there: `Cmd+S` on a selection, or
a drop. It survives navigation, is remembered across windows, and is a
location (`Shelf`) whose rows are its items with their real columns. It is
the staging area NeXT had and the thing that makes "carry three files from
three folders into one app" a sequence of keystrokes: select, `Cmd+S`,
navigate, select, `Cmd+S`, go to the Shelf, select all, drag out (when 9.4's
third case exists) or run a verb. An item whose file is gone is drawn dimmed
with "missing" in its kind column, not removed, until the user removes it.
Costs one `Rows` and a list in `~/.local/state/aurora/files/shelf`.

---

## 10. The data model

The framework's 4.5 `Rows`, extended to what the explorer needs. Everything
below is a test as well as a type.

### 10.1 Location

```cpp
namespace aurora::files {

struct Location {
    enum class Kind : uint8_t { Dir, Query, DerivedFrom, UsedIn, Shelf, Flat };
    Kind        kind;
    std::string value;              // path (Dir, DerivedFrom, UsedIn, Flat) or query name
    std::string Title() const;      // breadcrumb text for non-Dir kinds
    std::string Key() const;        // sha256(kind, value): the remembered-state key
    bool operator==(const Location&) const;
};

}
```

The breadcrumb, history, remembered state, the window title and the status
line all key off `Location`. A relation location is what makes provenance
navigable (section 2.7).

### 10.2 Cells are typed

```cpp
namespace aurora::ui {

enum class Cell : uint8_t { Ready, Pending, Unknown };   // unchanged: Unknown renders the word

enum class Kind : uint8_t { Folder, File, Symlink, Other };
struct TypeOf { std::string mime; enum { ByName, ByContent } source; bool disagrees; };
struct Prov   { std::string app, verb, domain; int32 writes; };   // only ever Ready or Unknown
struct Thumb  { std::string cachePath; int32 w, h; };              // bounds-checked before Draw

using Value = std::variant<std::monostate, std::string, int64_t, time_t, Kind, TypeOf, Prov, Thumb>;
struct CellValue { Cell state; Value v; };

}
```

Sorting compares `Value`s, never their text; a renderer per `Value` type
draws the text (relative dates, human sizes, the dimmed name-derived kind).
`Prov` has no `Pending` state the user ever sees for long: it is `Pending`
only between `Want()` and the one batched reply.

### 10.3 Sources and overlays

```cpp
namespace aurora::files {

// readdir on the window thread (under 2 ms); everything else on one worker.
class DirRows : public ui::Rows {
public:
    explicit DirRows(std::string path, ui::CancelToken);
    int32 Count() const override;                       // after readdir
    ui::CellValue Cell(int32 row, int32 col) const override;   // never blocks
    void Want(int32 first, int32 last) override;        // the worker drains nearest-first: lstat, then sniff
private:
    // names: ready at construction. stat, kind: filled by the worker.
    // The worker re-reads the wanted range between files; a range that moved away is not worked.
};

// Layered: asks the index for the visible range in ONE call and never more than once per path.
class ProvRows : public ui::Rows {           // wraps a Rows; adds the Made-by column
public:
    ProvRows(ui::Rows& under, BusClient&);
    void Want(int32 first, int32 last) override;   // index.lookup@v1 {files: [...]} for rows not yet asked
};

// Layered: thumbnails for the gallery. Cache hit -> Ready at once; miss -> enqueue a preview@v1.
class ThumbRows : public ui::Rows {
public:
    ThumbRows(ui::Rows& under, Previewer&, int32 px);
    void Want(int32 first, int32 last) override;   // at most 2 in flight; nearest-first; cancel on range move
};

class QueryRows : public ui::Rows { /* index.run@v1, then index.next@v1 long-poll; appends */ };
class RelationRows : public ui::Rows { /* index.show@v1: derived_from or used_in of one path */ };
class ShelfRows : public ui::Rows { /* the shelf file; DirRows-like stat per item */ };
class FlatRows : public ui::Rows { /* bounded recursive walk; Count() grows; appends */ };

}
```

The contract each layer inherits from 4.5 (never blocks, `Want()` is the only
hint, `changed()` outside the visible range costs one comparison) plus two
new lines:

- **An overlay asks each underlying row at most once.** `ProvRows` keeps a
  per-path state (`NotAsked, Asked, Ready, Unknown`); scrolling back over a
  row does not re-ask. Navigate-away discards the layer.
- **Batched calls are bounded.** `index.lookup@v1` takes at most 500 paths
  (the index's own `maxHits`); a `Want()` range larger than that is served in
  visible-first chunks.

### 10.4 Order, filter, selection

```cpp
struct SortSpec { int32 col; bool descending; bool foldersFirst; };

class Ordering {               // owned by the content view, shared by the three renderers
public:
    void Sort(const SortSpec&, const ui::Rows&);    // builds `order` ONCE from a snapshot; section 7
    void Filter(std::string needle, const ui::Rows&); // builds `shown` over `order`; names only
    int32 ViewToSource(int32 v) const;  int32 SourceToView(int32 s) const;  // -1 if filtered out
    bool  Partial() const;              // rows appended since the last Sort(); draws the hollow arrow
private:
    std::vector<int32> order;           // view -> source
    std::vector<int32> shown;           // filtered view -> order index
};

// Selection is source rows, so a re-sort or a filter keeps the same files selected.
ui::State<std::vector<int32>> selection;     // the context menu, status line and pane bind to it
ui::State<int32>              anchor;         // for Shift-extend and "keep on screen" after a switch
```

`changed(first, last)` from a source maps through `SourceToView` for the
invalidation and never touches `order`. That is rule 2 of section 7 as a
type.

### 10.5 Remembered state

One small file per location under `~/.local/state/aurora/files/views/<Key>`:
view, sort, column widths and order, scroll offset, selection names, pane
shown, gallery tile size. Written on navigate-away and on close, read before
the first frame of a location (it is a few hundred bytes; the read is on the
window thread and bounded). Never an xattr on the folder: the explorer holds
`read` over the home and writes only to its own path. A file that does not
parse is ignored and overwritten, never a dialog.

### 10.6 The previewer

```cpp
class Previewer {              // one per window; owns the in-flight set and the cache index
public:
    // Looks up the cache; else invokes preview@v1 of the app accepting `type`, at most `px`.
    // The callback runs on the window thread with a bounds-checked Thumb or an error line.
    // A request whose seq is no longer current when the reply lands is dropped.
    uint64 Request(const std::string& path, const ui::TypeOf&, int32 px, std::function<void(Result)>);
    void   Cancel(uint64 seq);
private:
    std::map<std::string, AppId> byType;   // from registry.verbs@v1 at start, refreshed on registry.apps change
};
```

---

## 11. The resize flicker: where the fix belongs

The brief asks whether the fix belongs in the canvas, the presenter or the
resize protocol. Reading the path (all verified in `present_wl.c`,
`server.cpp`, `canvas.cpp`):

1. `xdg_toplevel.configure` arrives → `top_configure` posts `AU_EV_RESIZE`;
   `xdg_surface.configure` arrives → `xs_configure` **acks it immediately**
   (`present_wl.c:77-81`). Wayland's contract is that the next commit after
   an ack carries a buffer at the configured size; this presenter acks before
   anything has drawn at that size, and every later commit of an old-size
   frame is a lie the compositor is allowed to display however it likes.
2. The window thread handles `AU_EV_RESIZE` in the same loop that drains
   the client's `AS_*` link (`server.cpp:1064`). If the client is mid-update
   (`BeginUpdate` sent, drawing opcodes streaming), `ApplyWindowResize` runs
   **between two of its draw calls**: `canvas.Init` reallocates and fills
   white (`canvas.cpp:14`), the client's remaining draws land on a canvas of a
   different size and clip, `EndUpdate` presents the mixture.
3. `ApplyWindowResize` then sends `B_WINDOW_RESIZED`, dirties the whole
   window and requests an update; the client lays out and redraws; the
   server presents again. Between 2 and 3, `directDraw` (a caret blink, a
   `BTextView` scroll) can present the white canvas on its own
   (`server.cpp:152`, the `directDraw` path).
4. Every present is `memfd_create` + `ftruncate` + `mmap` + `memcpy` of the
   whole canvas + a new `wl_shm_pool` and `wl_buffer`
   (`present_wl.c:419-436`): 19 MB copied and a buffer created per frame at
   scale 1.45, resize or not.

So three distinct defects, and they live in three places:

| defect | where | fix | what it removes |
|---|---|---|---|
| ack before draw | **presenter + server (the protocol)** | record the configure's serial as *pending*; `ApplyWindowResize` carries it; the server acks it **immediately before the commit of the first `EndUpdate` whose canvas is the configured size** and never commits an older-size buffer after the ack | the compositor displaying mismatched buffers; the stretched or clipped frame during a drag |
| resize mid-update | **server (the protocol)** | `AU_EV_RESIZE` while `inUpdate` is deferred until `EndUpdate` (coalescing to the last size); `directDraw` presents are suppressed while a resize is pending | the half-white frame; the frame drawn on the wrong size |
| the white fill and reallocation | **canvas** | `Init` resizes without filling (the update's per-view background fill covers every visible pixel anyway; verified in the update model of README section 3) and keeps capacity grow-only so a drag does not reallocate per event | ~5.4 ms and 19 MB per event; **not** the flicker |
| memcpy and a buffer per frame | **presenter** | two or three `wl_shm` pools kept and reused on `wl_buffer.release`; the canvas draws into the pool's memory directly or the copy is at least not a fresh mapping | per-frame cost, which is the explorer's scroll budget, not resize |

The honest answer to the brief's question: **the protocol**. Fixing the
canvas alone makes resize cheaper and still flickers; fixing the ack and the
mid-update race makes it correct and still costs 5 ms; both together are the
feature. The order is protocol first, because correctness; canvas second,
because it is a two-line change once the protocol no longer presents the
intermediate state; presenter buffer reuse third, because it pays on every
scroll frame of the explorer and is independent.

What the compositor should do meanwhile, and already does by Wayland's
semantics: show the last committed buffer until a new one arrives. If the
compositor is found to stretch an old buffer to the new geometry during a
resize grab, that is a fourth defect and it is the compositor's; unverified
either way.

What the explorer does about resize, independent of the fix: the list's
`B_FOLLOW_ALL` plus a fixed row height means a resize is a `Want()` with a
new range and a redraw of the band that appeared, nothing else; the pane
hides below its minimum rather than squeezing; the breadcrumb elides from
the middle with fixed outer segments. The explorer's own resize work is
arithmetic, as the framework's 2.3 requires, and the stage E1 test times it.

All of this is in `kits/compat/`, held by another agent today. It is a
prerequisite of stage E1 and listed as such; the explorer's design does not
depend on *who* fixes it.

---

## 12. Agent-drivable as a design goal

0017 gives an agent the tree and the text of every window under `ui:read`
(verified). The explorer has to make that *sufficient*, which demands four
disciplines, three of which the framework already requires:

1. **Every view has a `.name()`**: `files`, `places`, `queries`, `shelf`,
   `pane`, `pane-info`, `pane-content`, `breadcrumb`, `breadcrumb-field`,
   `status`, `filter`, `column-0..n`, `toolbar-list`, `toolbar-columns`,
   `toolbar-gallery`. `aurora ui tree` finds each; `run.sh` asserts each.
2. **Every cell is a `DrawString`**, so `aurora ui text files` returns the
   visible rows in reading order. No row cache blitted as a bitmap; thumbnails
   are the one bitmap per tile, and the tile's name is still a string run.
   Column views are separate `BView`s, which keeps each under the 512-run
   bound.
3. **State that matters is drawn as text in the status line**, because the
   tree has no selection, sort or focus (0017: `focused` and `enabled` are
   null; verified). The status line, left to right, always reads:
   `<location title> · <N items> · <M selected: first, second…> · sorted by
   <col> <asc|desc> [partial] · <view> · [filter: x] · [→ typeahead]`. That
   line *is* the explorer's state API. An agent reads it the way a person
   does, and a test asserts it against injected input.
4. **Keyboard-complete** (9.1), so that when input injection into a real
   session exists (0022 lists virtual input for domain clients as open) an
   agent drives the explorer with the same keys a person uses and no verb
   surface has to be designed for it. Today `--test-input` drives it headless,
   which is what the tests do.

What this does not add: a bus verb surface (`files.goto@v1`, `files.select@v1`)
for agents. It would be a second way to do what keys do, it needs a
capability class that does not exist (`ui:drive`), and the a11y record's
reason for `ui:read` being a capability (every window's text is a password
manager's text) applies doubly to driving. If it comes, it is a record of its
own and the explorer's model (section 10) already has the entry points:
`Navigate(Location)`, `Select(names)`, `Sort(spec)`, `Filter(text)`.

---

## 13. Additions to the framework, and what they cost

The brief's rule: extend the toolkit, do not redesign it; name each addition
and its cost.

| addition | where | why the explorer needs it | cost |
|---|---|---|---|
| **typed `Value` in `CellValue`** | `aurora::ui` 4.5 | sorting by size, date, kind, provenance; relative-date rendering | the variant and a renderer per alternative; a day inside the list stage |
| **`Ordering`** (permutation + filter over a `Rows`) | `aurora::ui`, beside `ListView` | section 7's rules as a type; shared by three views | two days, with the late-value test |
| **`Pane`** (info half + content half, bitmap draw with alpha fade) | `aurora::ui` component | section 6 | two days; the fade is a `State<float>` set by a timer, already expressible |
| **`Gallery`** renderer over `Rows` | `aurora::ui` | section 4.3 | three days; it is the list with a 2-D index map and the glyph set |
| **`Columns`** (N `ListView`s + the scroll) | `aurora::ui` | section 4.2 | two to three days |
| **`BusClient` in the kit for a window** | `aurora::ui::AuroraWindow` | no child processes; the a11y service shows the pattern | a day, mostly cancellation on quit |
| **drag out: `DragMessage` → `wl_data_source`** | `kits/compat/appserver` (presenter + server) | 9.4 case 3 | three to five days; held by another agent; also needs 0020's grant to mean anything in a domain |
| **the resize protocol fix** | presenter + server + canvas | section 11 | one to two days; held by another agent |

Not in the kit, in Go:

| addition | where | cost |
|---|---|---|
| `index.lookup@v1 {files[]} → {per file: latest version or absent}` | `index/service.go` | half a day |
| `index:read` capability class | `contracts/manifest`, `controller/internal/invoke/launch.go`, `index/access.go` | a day, with the demo step that a domain without it still sees only its own files |
| `mime_hint` on a path selection | `contracts/plumb/resolve.go` | half a day |
| scratch output for a `read` verb | `controller/internal/invoke` | a day, with the test that the index never sees it |
| `preview@v1` in Lumen (PNG, JPEG, `max_w/max_h`, bgra8 to the scratch file) | `apps/lumen` | a day |
| `move@v1`, `copy@v1`, `delete@v1` (`destructive`), `rename@v1` | a new app or `apps/files-verbs` | not costed; needed for the write half of 9.4 and for "delete is a verb"; the explorer ships read-only without them and says so |

---

## 14. Build order

Each stage ends in something a reviewer runs; each is shippable alone;
ordered by uncertainty removed per day. **F** stages are the framework's
(`docs/aurora-ui-framework.md` section 5) and are prerequisites, not repeated;
**E** stages are the explorer's. "Needs" names the framework or Go work that
must land first.

**E0: prerequisites not in this leg.** F1 (the watchdog); F2a (the grid
experiment, which decides the list widget); the hang-on-close bug; the resize
protocol fix (section 11). The first two are the framework's stages 1-2; the
last two are in `kits/compat/`.

**E1: the instant list (three days). Needs F1, F2a/2b, F3.** `demos/browser`
rebuilt as `demos/navigator` on `AuroraWindow`: `DirRows` with the worker,
typed cells, the five columns with *unknown* and the dimmed name-kind, the
status line, in-process `BusClient`, no child process anywhere. *Run:*
`run.sh` measures `exec` to the first capture with the directory's names
(target under 100 ms), a navigation key to the new names (one frame), the
watchdog CSV with zero handlers over 8 ms, a resize drag at the grip with no
frame containing a white band (the section 11 test; depends on E0), and
`aurora ui text files` equal to the visible rows. *Decides:* whether the
looper path's latency makes "names, then sizes" visibly late (the framework's
6.3).

**E2: location, history, breadcrumb, keys, type-ahead, memory (three days).
Needs F5.** `Location`, the stack, the breadcrumb with elision and `Cmd+L`,
the full key map of 9.1 except Space and `/`, type-ahead in the status line,
remembered state per location. *Run:* a scripted walk down three levels and
back with the selection restored at each step; type-ahead `p`,`h`,`o`
selecting the first `pho…` and the status line reading `→ pho`; a narrow
window eliding the breadcrumb's middle with the outer segments at fixed
pixels; `aurora ui text status` carrying the whole state line.

**E3: sorting and the filter (two days).** `Ordering`; header clicks; the
hollow arrow; the whole-column fetch; `/` and the filter bar. *Run:* the
late-value test (a worker delayed 200 ms per row; sort by size clicked at
row 10; assert the order does not change until the last value lands and then
changes once, and that no row moves afterwards when a value is updated in
place); a filter that hides a selected row and the status line saying so.

**E4: verbs and provenance (three days, one of them Go). Needs F6,
`index.lookup@v1`, `index:read`, `mime_hint`.** `PopupFromPlumb()` at the
pointer with effects marked; `ProvRows` batching the visible range; the pane's
information half with its links; relation locations. *Run:* against a real
busd, controllerd and indexd (the live-query demo's harness): the Made-by
column reads `Lumen resize@v1` for a file Lumen made and *unknown* for one
`cp` made, from one `index.lookup@v1` per screen (counted on the bus log);
a renamed PNG lists Lumen's verbs, not the JPEG ones; following "from"
opens the derived-from location with the right rows and Back returns.

**E5: the preview pane (three days, one of them Go). Needs `preview@v1` in
Lumen and the scratch output, or the base64 interim.** `Previewer`, the
content half, the fade, the cancel-by-sequence, the 60 ms keyboard hold, text
kinds in-process. *Run:* select a PNG, capture within 150 ms shows its pixels
in the pane and the bus log shows one `registry.invoke@v1` of `preview@v1`
with a `ro` grant of exactly that file and no `provenance.created`; hold Down
across fifty files, assert one invoke; a crafted PNG that crashes the decoder
(a known libpng-class malformed file, or a decoder built with a deliberate
abort) leaves the explorer running with "Preview failed" in the pane; measure
select-to-pixels p50/p95 and the domain's share of it. *Decides:* whether
10-11 ms holds with a real decoder (section 15).

**E6: the preview tool (two days).** Space; the second window; Left/Right
following; Enter opening. *Run:* a capture of the tool at 80% of the output
with the image and the footer; the compositor's frame stats during a
Left/Right sweep of twenty images (the two-surface lock contention, measured
not assumed); Escape returns focus to the list with the selection intact.

**E7: the column browser (three days).** `Columns`; the scroll on overflow;
the pane as the last column. *Run:* a keyboard descent of five levels with
each column's `aurora ui text` matching its directory; a sixth level
triggering the 150 ms scroll, asserted ahead of linear on its first frames
(0021's test shape); `Cmd+2` keeping the selected file on screen.

**E8: the gallery (three days). Needs E5.** `Gallery`, `ThumbRows`, the cache,
the glyph set. *Run:* a folder of 200 images at 128 px: first screen's
thumbnails within one second from cold (counted invokes equal the visible
tiles, two in flight at most), zero invokes from warm; scroll by a screen and
assert tiles never moved after appearing; `aurora ui text files` returns the
tile names.

**E9: queries as locations (three days).** The Queries sidebar section, the
form, `QueryRows` with the long poll, the status line's wording. *Run:* the
live-query demo's flow from the UI: save a query from the form, run Lumen
through the controller, assert the new file appends at the end under the
hairline within 100 ms of `provenance.created` (the demo measured 1.4 ms to a
CLI watcher; the UI's number is new), the arrow hollow, and a `cp` of a
matching file *not* appearing, with the status line reading exactly the
promised text.

**E10: the Shelf and drag out (two days in the explorer; the kit's drag
source and 0020's grant are outside it).** `ShelfRows`, `Cmd+S`, in-window
drops onto the Shelf; when the kit's `wl_data_source` lands, a drag out
carrying `text/uri-list`. *Run:* the Shelf persisting across windows; a
missing item dimmed; when drag-out exists, 0020's refusal log line for a drop
onto a domain client, then the rewritten path when the grant exists.

**Unscheduled, and why:** flat view (`FlatRows`; wants the append rule
proven by E9 first); the write verbs and with them in-explorer move/copy and
delete (not the explorer's code; it ships read-only and its menu says so);
batch rename (needs `rename@v1`); HVIF icons for kinds without thumbnails
(the icon system); `shell@v1` at a folder (the terminal in a domain); remote
mounts (a `host:` object and Customs); tags.

Totals: E1-E10 about **27 working days** of the explorer's author, plus about
**four days of Go** (lookup, `index:read`, hint, scratch, Lumen's preview) and
the two `kits/compat/` items held elsewhere. After the framework's two to
three weeks that is roughly five to six weeks to E10; E1-E5 alone, which is
the explorer people would recognise, is about three.

---

## 15. Where this is most likely wrong

The section to come back to.

**The domain cost with a real decoder.** 10-11 ms is `domain run /bin/true`.
A Go binary with image decoders, `/usr` bound, first execution cold, may be
30-60 ms, and invokes in one domain are serialised. For the pane that is
still under the press JND. For the gallery it turns "one second from cold"
into three, and a resident previewer domain is the fix: a domain launched
once (as 0022 launches windowed apps) that is *handed files one at a time*,
which is 0020's missing controller verb ("mounts into a running domain") by
another name. If E5's measurement says so, that verb moves up the whole
project's priority list and this document should say it did.

**The explorer's authority.** Section 3.1 bets on `~/` as an ambient read
grant for one app, against the manifest's own comment. The fallback (Places
as grants through the powerbox) is designed in, but the powerbox the fallback
needs is compositor-drawn and not built (0011), so the fallback's first run
is worse than the bet's. If the team refuses the bet, E1 should ship with
`BROWSER_DIR`-style roots from the launch and the sidebar labelled honestly
until 0011 lands.

**`BColumnListView` and the permutation.** If the grid sorts inside
`UpdateRow` or re-lays out on `SetField`, section 7's rules fight the widget
and the framework's 2b (`ListView`) becomes mandatory for the explorer, not
optional. The framework's 6.3 already flags this; E3's late-value test is
where it bites.

**The scratch output's shape.** A file the controller creates in the caller's
own write path and grants to another domain is a new kind of grant (an
output that is not an output). It may be cleaner as an fd passed over the
trusted socket, which Aurora does not do anywhere today. The base64 interim
may end up living longer than intended; if so, the log-growth problem is
real and `ephemeral` on invoke replies must exist first.

**The column browser's scroll.** It is the one geometry animation here, and
it moves the clicked item when pointer-driven. If testing shows people click
in columns as often as they arrow through them, the right fix is Finder's:
let the scroll be instant and accept that the eye re-finds the column, or
make the minimum width such that it rarely overflows. The 150 ms `move` may
be the wrong answer for both audiences.

**The status line as the agent's API.** It is the right discipline and the
wrong long-term mechanism: a line of text with separators is a format, and
the moment two tools parse it, it is a contract nobody declared. If agents
use it, give it a schema (a `files.state/1` JSON drawn as the line's
tooltip is not enough; the line itself is what the tree carries). Expect to
regret the `·`.

**Type-ahead against Space and `/`.** Finder's rule (Space within the window
extends the prefix) works there because its window is short. A user who
types slowly will get the preview tool mid-name. The 1 s window may need to
be 1.5 s for type-ahead and the status line's `→` must be prominent enough
that the mode is never a surprise. Watch for it in E2 and E6.

**Everything about drag out.** It depends on two pieces in other people's
directories and one decision (0020's running-domain grant) nobody has made.
The Shelf is designed so the explorer is useful without it, but "drag as the
verb" is the Tracker idea this document claims to take, and without drag out
it has taken half of it.

**The relation locations may be too clever.** "Derived from" as a folder is
the feature only Aurora can have, and it may also be the one nobody opens
twice. The pane's links are cheap; the location kind costs a `Rows`, a
breadcrumb case and history handling. If E4's reviewer never follows a link
after the demo, fold the relation into the pane and drop the location kind.

---

## 16. References

Grades: **verified** (read this session, in the tree or from the primary
page), **abstract**, **secondary**, **unreached**.

**In this tree (all verified)**

- `docs/aurora-ui-framework.md` sections 2.1-2.4, 3.5, 4.5, 5, 6.3;
  `docs/file-navigator-plan.md`; `demos/browser/browser.cpp` and `README.md`.
- `index/query.go`, `index/service.go` (the long poll, `maxHits`,
  `index.show@v1`'s fields), `index/README.md` (the 1.4 ms claim, not re-run),
  `demos/live-query/run.sh` (header: the capability step).
- `contracts/plumb/resolve.go`, `README.md` (domain callers resolve by name),
  `mime.go` (`DetectMIME`, 512 bytes, content beats extension).
- `controller/README.md`: the 10-11 ms `domain run` measurement; `read`
  verbs have no output or provenance; `--exact` single-file grants; outputs
  are provenance records; invokes per domain serialised.
- `contracts/decisions/0007`, `0009`, `0010` (section 7, motion), `0011`
  (the picker is not built), `0016`, `0017` (the tree; `focused`/`enabled`
  null; `ephemeral` replies), `0018` (rights; enforcement not yet at use
  sites), `0020` (drop-as-grant unbuilt; the running-domain verb missing),
  `0021` (compositor-drawn Deskbar; the 140 ms ease; title stripping),
  `0022` (domains per launch, destroyed at exit; the Files manifest comment;
  hang-on-close 4 of 10).
- `apps/browser/manifest.toml`; `apps/lumen/manifest.toml`;
  `apps/ffmpeg/manifest.toml` (`poster@v1`).
- `kits/render/present_wl.c` (lines 77-97, 415-436),
  `server.cpp` (152, 660-680, 799-803, 944-975, 1055-1066),
  `kits/render/canvas.cpp` (9-15); `kits/compat/README.md` sections 3, 7, 8, 12, 13;
  `kits/compat/a11y_bus.cpp` (a Haiku app as a bus service).
- `compositor/README.md` (resize grabs; `--test-input` press/drag/release;
  `--frame-stats`); `bus/server/server.go` (`MaxSegmentBytes`).

**Navigators**

- [HAIKU-TRACKER] Haiku User Guide, "Tracker".
  https://www.haiku-os.org/docs/userguide/en/tracker.html — **verified**:
  type-ahead ("typing the first few letters of a filename will jump to the
  first file matching these starting characters", then containing, then
  attributes; shown in the window's corner); a separate type-ahead
  filtering mode that sticks until Escape; the Add-Ons context submenu
  ("offers you every generic Tracker add-on and those that can handle the
  selected file(s)"); per-window saved position and size; right-drag
  copy/move/link.
- [HAIKU-ADDONS] Haiku User Guide, "Tracker add-ons".
  https://www.haiku-os.org/docs/userguide/en/tracker-add-ons.html —
  **verified**: "Applications can install add-ons so they can be invoked
  easily on a selection of files from Tracker"; only add-ons that can handle
  the file type are offered.
- [HAIKU-QUERIES] Haiku User Guide, "Queries".
  https://www.haiku-os.org/docs/userguide/en/queries.html — **verified**:
  queries are saved formulas re-run on open; "A query is live, i.e. if a
  file that matches your search criteria appears or disappears from your
  system, this change is reflected in your results in real-time"; purged
  after seven days by default.
- [MS-PREVIEW] Microsoft, "Preview Handlers and Shell Preview Host".
  https://learn.microsoft.com/en-us/windows/win32/shell/preview-handlers —
  **verified**: "Preview handlers always run out of process"; "By default,
  preview handlers run in a low integrity level (IL) process for security
  reasons"; "The system provides a surrogate host for this in the
  Prevhost.exe file."
- [APPLE-QL] Apple, "View and edit files with Quick Look on Mac".
  https://support.apple.com/guide/mac-help/view-and-edit-files-with-quick-look-mh14119/mac
  — **verified**: "a fast, full-size preview of nearly any kind of file
  without opening the file"; "select one or more items, then press the Space
  bar." Quick Look generators running out of process in a sandbox:
  **unreached** (developer.apple.com refused the fetch); stated as secondary
  from general knowledge of `quicklookd` and Quick Look extensions.
- [FINDER-COLUMNS] Finder column view and the NeXT File Viewer's Miller
  columns — **secondary** (Wikipedia's NeXTSTEP article names Miller columns
  as the File Viewer's browsing method; Apple's column-view help page did not
  render).
- [NEXT-SHELF] The NeXTSTEP Shelf — **secondary**: Wikipedia confirms the
  Shelf as a NeXTSTEP introduction; the 3.3 User Guide at nextcomputers.org
  returned 403. The description in 2.2 is from memory of the File Viewer and
  is marked so.
- [RANGER] ranger README and manual. https://github.com/ranger/ranger,
  https://ranger.fm/ranger.1.html — **verified**: "The third column shows a
  preview of the current file. The second is the main column and the first
  shows the parent directory"; `bulkrename` "opens a list of selected files
  in an external editor ... it will generate a shell script which does bulk
  renaming according to the changes you did in the file."
- [DOLPHIN] KDE UserBase, "Dolphin". https://userbase.kde.org/Dolphin —
  **secondary**: "Add a terminal in the directory you are currently
  browsing"; "optional informational panel"; "Split windows"; "Remote and
  pseudo-filesystem file management through KIO". The handbook pages
  (F4, Ctrl+I, F3) returned 404 and the key bindings are stated from
  memory.
- [DOPUS] Directory Opus "Flat View" — **unreached** (the manual page is a
  placeholder); described as commonly understood.
- [EXPLORER] Windows Explorer's breadcrumb/path field and details view —
  common knowledge, not fetched.

**Latency, motion and HIG**: as cited in `docs/aurora-ui-framework.md`
section 7 ([NG-2014], [DEBER-2015], [KAARESOJA-2014], [APPLE-HIG-1992],
[MS-WIG-1995], [HAIKU-HIG], [COCKBURN-2007], [LANDAUER-1985],
[NNG-HAMBURGER], [NNG-FLAT-2017]) and in `contracts/decisions/0010` section
7; not re-fetched here.

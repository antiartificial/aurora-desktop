# Roadmap

What is built, what is next, and what is deliberately not being built. Each item says how you
would check it yourself, so none of it has to be taken on trust.

Target dates are omitted on purpose. This is one person and a set of agents working evenings, so
the order below is deliberate and the timing is not predictable. Dated status snapshots record
when implementation and acceptance evidence was last reconciled.

---

## Built and checkable today

Each of these has a demo under `demos/` that starts a real stack, asserts on decoded output,
and exits non-zero on failure. Run `make demos` to check the lot, or a single `run.sh` to check
one claim.

| | what you get | check it |
|---|---|---|
| **Typed verbs and domains** | Every action is a verb from a manifest. Running one builds a bubblewrap sandbox with its own subordinate uid, granted exactly one input and one output file. | `demos/full-stack/run.sh` |
| **Provenance you can verify** | Every output file records which app, which verb, which grants and which capability handles made it, as a file attribute and as an event in a hash-chained log. | `controller provenance FILE --verify` |
| **A trusted path** | Approval prompts are drawn by the compositor. A client has no protocol object for one and the capture path runs before the overlay, so a client can neither read nor forge a confirm. | `demos/capability-indicator/run.sh` |
| **Haiku's real Interface Kit** | Haiku's unmodified Interface Kit, compiled in place, running as Wayland apps: buttons, checkboxes, radio groups, sliders, tabs, lists, menus, the colour control. | `demos/kitchen-sink/run.sh` |
| **A compositor with real glass** | Dual-Kawase blur, Flip 3D switcher, fractional-scale HiDPI, XWayland, IME, window decorations with edge resize. The animated wallpaper pauses when opaque fullscreen content covers the output. | `demos/theme-drift/run.sh`; `demos/wallpaper-occlusion/run.sh` |
| **Drag and drop both ways** | Files and rich text in and out of Aurora, with every representation the source offered; a sandboxed app's paths are withheld from the host rather than leaked. | `demos/drag-drop/run.sh` |
| **Live queries** | An index built from provenance events; a saved query streams new files as they are made, and a domain sees only its own. | `demos/live-query/run.sh` |
| **Agents as first-class callers** | MCP tools generated from the same manifests apps use, with destructive calls stopping at a person. | `demos/agent-gateway/run.sh` |
| **Crash survival** | The compositor is a supervised service: kill it and it returns with its scale, background, dock and font, and reports the crash on the bus. | `demos/crash-survival/run.sh` |

---

## Current implementation status and acceptance

### Milestone readout (2026-12-26, `architecture-review-lanes`)

| Milestone | Status | Recorded automated evidence | Remaining human / host gates |
|---|---|---|---|
| **M1 — Green baseline, Haiku pin & Settings** | **Implemented & validated** | `make standalone` (17/17 Go modules); Haiku pinned in `kits/upstream` (`3145eee8`); `kits/build` CTest **78/78**; compositor Settings widened (`632px`) with adaptive tabs (`chrome` 12/12, unit 265/265, 19/20 integration suites green, 0 warnings, 0 Aurora import cycles); `registrar.cpp` Release exit hang fixed (3x 17/17 Release CTests). | Host-side `make test` & `make demos` outside nested sandbox (userns/cgroup Go tests + Xwayland). |
| **M2 — Live desktop & Atlas Stages 2–11 acceptance** | **Ready for live session** | Fresh `make build` (`./aurora-up --build-only`) completed cleanly into `build/bin`, `compositor/target/release`, and `kits/build`. | Interactive `make desktop` review (pointer UX, `Videos/sparkle-wave.mp4` seeking, Settings, Terminal/Nano, catalog consent prompts, Deskbar host blocking). |
| **M3 — File export authority (ADR 0029 + 0018)** | **Implemented & validated** | `bus` `staged` access tier (`bus.lease@v1` refuses), real rights on `capbus.Mint`, `registry.export@v1` (`O_NOFOLLOW` staging, TTL/unread cleanup, `provenance.exported`), compositor single-file drag-out hook, `aurora export`, `demos/file-export/run.sh` (**9/9 PASS**). | Multi-file/dir/write export prompt timing; Haiku `B_SIMPLE_DATA` drag-out; live drag-out UX review. |
| **M4 — Atlas Stage 12 & bidi/modularization** | **Implemented & validated** | `ParseAllAtlasColumns` + `ColumnDispatcher`, `QueryViewModel` (`index.*`), `TabModel` + `TabStrip`, ICU `ubidi` shaping in `kits/render/fonts.cpp` with verified RTL goldens (`preview` 60/60). | Live visual review of tabs, saved query windows, third-party columns, and RTL filenames. |
| **M5 — Agent, A11y & Haiku pooled damage** | **Implemented & validated** | Truthful `enabled`/`focused` in `aurora.ui.tree/1` (`iface_a11y_state` 83 checks, zero `HAIKU_SRC` patches); `app_server` on `au_wl_win_present_damage` (`iface_present_damage` 168 checks, partial ~1.7–2.6 µs vs ~162–397 µs full); `gateway` `PolicyFromCaps`, live revocation, ephemeral `ui.*` MCP tools, strict effect/`approval_request_id` correlation, and CLI flags (`32` top-level tests under `-race`). | Live agent-driven `aurora.ui.*` and destructive-action review. |
| **M6 — Bare-metal DRM & cross-distro** | **Parked** | Parked per operator direction; `--drm` remains unexecuted on a physical text VT. | Physical text-VT `harness/bare-metal` run when unparked. |
| **M7 — Shelf, batch verbs & Deskbar live ops** | **Implemented & validated** | `Selection` (`Ctrl+Space`), `CommandRegistry` + Command Palette (`Ctrl+K`/`Ctrl+P`), Atlas `ShelfModel`/`ShelfBar` + `shelf.run_batch`; `invoke.started`/`registry.cancel@v1`, `inputs[]` batch grants + grant-derived `effect_preview`, external `"Aurora cannot undo this."` prompt line; `cardinality="many"` verbs in Lumen/ImageMagick/ffmpeg + `demos/batch-verbs/run.sh` (**28/28 PASS**); Deskbar live running verbs/Cancel/`/domain/data` (`deskbar` 11/11), indicator `source: gesture` (`indicator` 10/10), `TransitionGroup`, and compositing contract (`docs/visual-system.md` §2.7). | Live UX review of Shelf, Command Palette, batch runs, and Deskbar Cancel. |
| **M8 — Recipes & schema-driven forms** | **Implemented & validated** | ADR `0030`, `contracts/recipe` Go module (`SaveFromProvenance`, fail-closed `RollupEffect`, `Runner`), `aurora recipe list\|show\|save\|run` (`shell`: 101 top-level tests), `aurora.recipe.*` MCP tools, and `kits/ui/schema_form.{h,cpp}` + Atlas `SchemaFormOverlay`. | Live UX review of recipe save/run and generated parameter forms. |
| **M9 — Snapshot transactions, agent domains & taint v0** | **Implemented & validated** | ADR `0031`, btrfs CoW `registry.tx.{begin,diff,commit,discard}@v1` (loud non-btrfs refusal) + Atlas `TxDiffOverlay` + `aurora tx`; attested `registry.agent.{spawn,stop,list}@v1` + `aurora agent`; union taint + `external`/export barrier + `registry.declassify@v1` + `aurora declassify`; `demos/transactions/run.sh` (**13/13 PASS**). | Live btrfs filesystem test and interactive Atlas Tx Diff commit/discard pass. |
| **M10 — Governance & Chronicle naming** | **Implemented & validated** | ADR `0032` officially names the log **Chronicle** (`aurora chronicle` alias wired); ADRs `0018`, `0019`, and `0029` ratified to `accepted`; README open question closed. | Push `Vitruvian` `3145eee8` for real `kits/upstream` submodule; push `architecture-review-lanes` after `gh auth login`. |

### Current status at a glance (2026-11-13)

| Workstream | Implementation | Recorded evidence | Still to close |
|---|---|---|---|
| **Atlas stages 0–11** | Implementation complete for the current scope; no known implementation blocker | Fresh `make build`; 210-frame `harness/atlas-demo`; `harness/atlas-drop-preview` allow/deny and isolated timestamped decode; `harness/atlas-drop-review` host file/directory browse and revoke plus an approved dropped-PNG preview rendered in Atlas; stages 0–1 accepted, with partial recorded review for stages 5 and 8–10; refreshed live isolated demo captured on 2026-11-13 at `/tmp/aurora-atlas-review-current.png` | Live product acceptance for stages 2–11: remaining visual, pointer, security, and performance checks listed in the stage ledger; Stage 12 is deferred |
| **Aurora desktop and terminal** | Shell, applications menu, Flip 3D switcher, window decorations/recovery, motion settings, shader/video wallpaper, and first-party terminal are implemented. Desktop Settings now includes an in-compositor video chooser rooted at HOME, starting in Downloads when present; it skips symlinks, offers common video formats, and persists the selected canonical path while enabling Video mode. Playback speed remains adjustable in Settings. The Applications menu scrolls in its own viewport, supports continuous edge scrolling, and has toggleable rapid-wheel acceleration enabled by default. The terminal receives the host-selected `SHELL` only when its executable resolves inside the sandbox's read-only `/usr` tree. **Refresh Aurora apps** applies no-consent manifest updates, removes unused apps, prompts separately for grant-widening updates and new permission-bearing app installs with signed compositor reviews bound to exact manifest digests, and defers running apps or any request lacking a complete trusted prompt. The terminal and Nano launch paths remain manifest-backed. | Fresh `make build`; live controller launch confirms isolated Terminal starts `/usr/bin/fish`; `AURORA_EXPECT_FIXED_FAMILY='Hack Nerd Font Mono' kits/build/compat/test_font` passes 28 checks and resolves the installed face; the launched domain exposes the font and a compositor capture shows legible terminal output alongside Atlas, Deskbar, and dock; compositor release build after app-catalog feedback change; rebuilt live Atlas demo captured on 2026-11-13 at `/tmp/aurora-atlas-current.png`; controller and compositor release builds after signed catalog-update prompt | Live interaction review for launching, switcher, edge reveal, resize recovery, fullscreen wallpaper suspension, choosing and playing a user video, settings, terminal typing/clipboard/scroll, and Nano launch/save; review Hack appearance in the live session. Live catalog refresh needs an interaction pass for updated, removed, running, consent-widening updates, and first-install allow/deny prompts. |
| **Media service and video seeking** | **Frame-extraction milestone complete:** isolated async image/PDF/video preview, caching, cancellation, and arbitrary timestamp seeking are implemented. Preview pane and Quick Look start at 50%; move the scrubber to any time between the endpoints—including any frame somewhere in the middle—then activate **Preview frame** to decode on demand. This is not limited to the midpoint. Dropped image preview now passes the composed Atlas UI route with a separate trusted decoder approval. | Synthetic MP4/WebM and real MP4 service checks; 210-frame walkthrough selects midpoint and later timestamps in Preview pane and Quick Look; `harness/atlas-drop-review` captures a host-dropped PNG preview after decoder approval | Hands-on check with user media and review of the trusted approval overlay in a live UI; this is acceptance work, not a missing extraction or midpoint-selection feature |
| **Linux adapter portability** | Host-specific behavior is behind the Linux adapter; Ubuntu 22.04 domain execution, strict bus namespace attestation, and TLS-through-profile validation work with native util-linux/bubblewrap | Checksum-verified Ubuntu 22.04.5 KVM runs complete strict domain attestation and the 89-check network-grants demo; matching openSUSE demo also passes | Live review of network profile controls and established-tunnel revocation |
| **Stage 12 and later scope** | In progress | `index.describe@v1` provides bounded ordered latest-visible provenance lookups; `registry.provenance.describe@v1` mediates up to 256 paths under the caller window's live read-only drops, serializes against release, and rewrites host paths to guest paths; Atlas has an opt-in **Show indexed provenance** list column that asynchronously requests visible rows in bounded batches and distinguishes unknown records from unavailable access; manifest schema/catalog carry `[[extends.atlas.column]]` declarations and first-install review displays them as non-authorizing metadata | Generic third-party column-provider dispatch, query windows, file drag-out authority flow, tabs, broader bidi, and related extensions |

Use the detailed dated notes below as evidence, not as a second backlog: the current remaining gates are summarized in this table and the Atlas stage ledger. “Implemented” is not the same as accepted in the live desktop.

**Selecting a video frame in Atlas:** open the file in Quick Look or select it with the Preview pane
open, move the timeline scrubber to the desired point, then choose **Preview frame**. It starts at
50% (the temporal midpoint, duration ÷ 2), and can be moved to any other timestamp between the
endpoints; for example, 60% chooses a later frame just past halfway. Decoding happens on demand.
For variable-frame-rate video,
the decoder returns the frame at or immediately before the requested timestamp. Masonry's automatic
card thumbnail remains a representative midpoint frame.

**Window bus boundary (decision 0028).** Controller-launched windows connect through their
per-domain socket under an attested `win-` identity; the sandbox sets both `AURORA_BUS_SOCKET` and
`AURORA_BUS_SOCK` to that socket. busd marks the registered window as surface-only and applies a
default-deny control allowlist. This enables the window's own surface publication, withdrawal, and
action channel while keeping general capability-minting and other bus control verbs unavailable.
This is an implemented trust boundary with an explicit decision record, not an incidental effect of
setting an environment variable. The remaining gate is live end-to-end interaction review of the
window surface and action route.

### Project status snapshot (2026-11-13, refreshed)

**Reading this snapshot.** “Implemented” means the code path is present; “validated” means an
automated, service, or build check is recorded; “captured” means a scripted UI flow recorded the
behavior; “accepted” means it was reviewed interactively in the target live UI. These are separate
gates. Atlas implementation milestones 0–11 are complete in this checkout; there are no known
implementation milestones left before the current Atlas scope is feature-complete. Product
acceptance is still open: stages 0–1 are accepted, stages 8–10 have partial scripted visual
evidence, and live acceptance remains for stages 2–11. Stage 12 is deferred scope. Video frame
extraction is implemented and service-validated for the midpoint and arbitrary timestamps, and the
Atlas walkthrough captures seeking to an interior frame. In Quick Look or the Preview pane, move
the scrubber to the desired point and activate **Preview frame**. The scrubber starts at 50%, the
temporal midpoint; 60% selects a point just past halfway. Seeking is by timestamp; variable-frame-
rate media may return the frame at or immediately before the requested time rather than an exact
ordinal frame number. Scrubbing alone does not repeatedly launch decodes. Only hands-on seeking
acceptance with user media remains; frame selection itself is complete.
Masonry cards use an automatic representative midpoint thumbnail; per-card timestamp selection is
not part of the current scope. Surface grant chips for domain publishers are derived by the
controller from the validated app manifest, overriding app-supplied claims. Atlas declares Wayland
access; user-selected drops are separate temporary grants scoped to the launched window and can be
released from Atlas.

**Milestone closeout.** Atlas stages 0–11 are implementation-complete; their remaining work is
recorded acceptance, including live pointer interaction, user-media previews, and security review.
No decoder or midpoint-selection feature is outstanding. Choose a video in the Preview pane or
Quick Look, drag its timeline to 50% for the middle frame (or any other point in the clip), then
activate **Preview frame**. Masonry's automatic thumbnail remains a representative midpoint; choosing
a different Masonry thumbnail per card is deferred. Aurora desktop and terminal implementation is
also present; their live interaction and Hack-font review gates are listed in the workstream table.

**Current milestone readout.** “Complete” below means implementation-complete unless a row says
**Accepted**. Atlas has no known implementation blocker in stages 0–11; its remaining work is the
live acceptance queue in the Atlas row, while Chronicle-style provenance browsing remains deferred
as Stage 12. The desktop, terminal, network controls, media provider, and Linux adapter have working
implementation and recorded build or focused runtime evidence. Remaining acceptance covers live
host-session interaction, personal-media seeking, dropped-file UI, and interactive network-policy
review; Ubuntu 22.04 KVM runtime, strict bus attestation, and TLS profile gates are closed. See
[`docs/atlas-preview-provider.md`](docs/atlas-preview-provider.md) for the media boundary and exact
video-seeking behavior.

**Directory-drop namespace correction (2026-11-12).** Controller one-shot helpers,
including approval preflight, now run as transient domain executions: their bus
connections remain namespace-attested, but their short-lived namespace does not
overwrite the long-lived window namespace used by `domain drop`. The adapter
and controller compile with this change. `harness/atlas-drop-review` now passes
both the read-only file flow and the approved directory flow end to end: each
mount appears in Atlas under `/run/aurora/drops/`, Atlas opens the approved folder
and shows `inside.txt`, and each release returns Atlas to private Home. The latest
captures are `harness/atlas-drop-review-out/directory-contents.png` and
`directory-revoked.png`. Live pointer review with a real host folder remains an
acceptance item.

**Agent action status.** Atlas now registers the per-window `surface.<publisher>` service and
handles `ui.action@v1` on the window loop. The six published actions, including `preview-frame`, operate on the current
selection; gateway calls must name an input path inside the operator profile roots, and Atlas verifies
that the path is selected (or is the current directory for New folder). Writes to host-drop paths are
blocked, and Trash remains recoverable. Mutating published actions are exposed to agents as
`destructive`, require the gateway approval subscription, and pause for the trusted compositor prompt
before dispatch; the gateway call ID correlates that prompt to the pollable call. After approval, the
controller rechecks that the same publisher still owns the same descriptor and the window is still
running, then checks action-specific grants against the current app manifest before routing. The controller wraps a
successful window response in the standard `ui.act@v1` receipt envelope using the validated published
action ID and effect, which the compositor surface header requires before showing success. `make build`
and `git diff --check` pass; interactive allow/deny and live action selection remain acceptance work.

**Accessibility service launch opt-in (2026-11-13).** Windowed app manifests can declare a validated `app.a11y_service = "ui.<slug>"`; the controller supplies that value as `AURORA_A11Y_SERVICE` in both sandboxed and explicit unsandboxed launch paths. The direct path also strips any inherited value first, so a controller environment variable cannot opt unrelated apps in. Enabling the service requires fresh consent because it exposes drawn UI text to session readers. Haiku Kitchen Sink opts in as `ui.kitchensink`; other apps remain off by default.

**Accessibility service bus binding (2026-11-13).** Live review found the opted-in Kitchen Sink was receiving `AURORA_A11Y_SERVICE` but could not serve its tree: surface-only domains may register only their own `surface.*` action endpoint. Domain registration now carries the one validated `ui.*` service from the manifest, and busd allows that exact name for that exact launched domain while continuing to reject arbitrary service names and other control verbs. `make build` and focused Go package builds succeed. A fresh live controller launch now answers `aurora ui tree kitchensink --json` with the attested owner identity and the full `aurora.ui.tree/1` tree. Other apps remain unopted-in; live checks for domain-scoped `ui:read` grants and agent workflows remain open.

**Accessibility state boundary.** The current tree can report window-level `active`, node-level `navigable`, visibility, clipping, and observed drawn text. It intentionally reports node `enabled` and `focused` as `null`: the compositor appserver receives view flags and drawing events, while Interface Kit keeps the control enabled state and current focus in the client process. Do not infer these from names, colors, or draw calls. Agent interaction can use declared surface actions and the existing navigability information, but precise per-control focus/disabled-state targeting needs an explicit client-to-appserver semantic update contract before those fields can be claimed.

**Personal video staged for live Atlas review (2026-11-13).** The 37.8-second 1080×1080 `sparkle-wave.mp4` from Downloads was copied (original unchanged) into the active isolated Atlas demo domain at `/domain/data/Videos/sparkle-wave.mp4`. Atlas is open at its domain data root in the live compositor, so the video is available under its Videos folder. This prepares a real-user-media acceptance pass; the scrubber, decoded middle frame, and video-wallpaper settings have not yet been exercised in the live UI.

New permission-bearing catalog apps now require a separate signed first-install review. The prompt shows the app's display name and ID, readable groups for requested access, the executable and arguments, image hash, runtimes, file types, app action schemas, events, settings, replicants, and migrations, plus the full candidate-manifest SHA-256 in the compositor-signed request. Approval is bound to that digest and rechecked before commit. The complete summary must fit the trusted page limit or the app remains deferred. Grant-free windowed apps still add without a prompt. New apps requiring non-Wayland device classes remain refused pending a supported device policy. The build passes; allow/deny and multi-page install prompts still need live review.

This snapshot separates code that is present from work accepted in a live desktop session. A
successful build or isolated service check is evidence for implementation; it does not close a
visual, interaction, or runtime acceptance gate. The latest recorded full build refresh completed
the Atlas/toolkit CMake build, compositor release build, and controller build. Focused installer
regression coverage now verifies that an executable nested in an app bundle keeps its relative
path in the installed image and that staging validates it beneath the pinned app root. Remaining
Atlas work is live acceptance. App-action lookup now
runs on a joined background task over its own bus connection, deduplicates in-flight requests,
and caches up to 128 path results briefly. Its **App actions…** row is wired to refresh in place
from a disabled loading note when discovery finishes, then open a focused verb list. The refreshed 135-frame recording shows **Finding actions…** refreshing to **10 actions**, both
preview surfaces decoding an interior timestamp, and successful `identify@v1` invocation. The walkthrough now moves focus into the app-action popup, selects `identify@v1` with Down, and invokes it with Return. Frame 114 visibly reports `completed identify@v1 (org.aurora.magick)`. Popup keyboard selection is verified in the isolated walkthrough; live action use remains open. Video seek plumbing is implemented;
it is not an outstanding feature.

A fresh `harness/atlas-demo` headless walkthrough completed successfully on 2026-11-12 with all
135 frames recorded, including both preview surfaces, midpoint and later-frame selection, the
controller-routed `preview-frame` action, asynchronous app-action discovery, keyboard selection of
`identify@v1`, and its completion receipt. The review artifact is
`/tmp/atlas-milestone-review.pSSxQG/atlas.mp4`; this confirms the scripted UI and isolated service
flow, while live pointer interaction and personal-media review remain open.

The 2026-11-12 Atlas refresh also moved theme-index loading and parsing to a joined background
worker. The read is capped at 64 KiB before parsing; unavailable, malformed, or unstartable optional
theme work leaves procedural icons available. The Places divider now keeps its pane between 160 and
360 logical pixels while preserving the remembered ratio as the preferred width; resizing the
window no longer makes the sidebar grow beyond that band. Double-clicking a split divider now
fully collapses its first pane and a second double-click restores the prior ratio; ordinary drag
resizing still honors pane limits. The full `cmake --build kits/build -j4`
completed successfully after the shared split API change, including Atlas, gallery, chooser, and
terminal targets. This is build evidence, not visual acceptance of theme icons or the responsive
sidebar. The Preview pane and Quick Look already support choosing an interior video frame: midpoint
is the initial position, and **Preview frame** decodes the scrubber's selected time on demand.

**Focused validation refresh (2026-11-12).** Atlas's polling directory-watch fallback detects an
in-place file edit in its worker-side metadata check, and the focused frame check passes. Shared
media-provider generations are now process-wide, so cancelling one window's preview cannot cancel
another window's request; the focused provider contract check passes. The network proxy has a
regression check that a policy change closes an already established CONNECT tunnel; the domain
package check passes. The Flip 3D switcher now has a geometry regression check that pointer focus
hinges a card face-on without moving it, changing its depth, or promoting it in the deck; its
focused compositor test passes. A full `cargo test --bin aurora-compositor` run now passes all
237 tests. It also caught two stale Deskbar assertions: one still classified interactive network
host rows as informational rows, and another measured a removed app-count label instead of the
visible **Applications** header. The assertions now match the current clickable row and rendered
header. A fresh `make build` on the 2026-11-12 checkout completed successfully into `build/bin`.
This is current build evidence; it does not close the remaining live Atlas, desktop, network, or
cross-distribution acceptance gates.

**Atlas provenance inspection (2026-11-12).** A file with a controller `user.aurora.provenance`
xattr now offers **Copy provenance JSON** under **More actions**. Atlas opens a no-follow descriptor,
checks the file identity before reading, caps the record at 64 KiB, and copies the raw record only
after the operator chooses the action. The status summary labels it as stored provenance that has
not been checked against the event log, distinguishes explicit false values from missing fields,
and bounds app, verb, and timestamp labels. `make build` completes successfully with this change.
Live clipboard and malformed/oversized record review remain open; Stage 12 provenance columns and
query windows remain deferred.

**Indexed provenance lookup in Atlas (2026-11-13).** The file context menu now offers **Show
indexed provenance**, which calls `index.describe@v1` for the selected path on a worker and rechecks
the row identity/version before displaying the result. An inaccessible or unindexed record is
reported as “not visible to this window,” never as proof that no record exists; visible records are
labeled as controller claims, not independently verified. The Atlas target builds successfully.
Cross-domain operator visibility and the manifest-driven list column remain open.

**Stage 12 provenance-column boundary (2026-11-13).** The existing per-file **Copy provenance
JSON** action is an inspection affordance for the stored `user.aurora.provenance` xattr; it is not
an event-log-verified attribution source and does not implement the planned provider column. The
column should use the Stage 9.3 batched `describe@v1` contract through indexd, return `unknown` when
the provider has no answer, and label the source/verification state. Do not promote the xattr into
a verified “Created by” value: it is a user-writable record and the design explicitly requires a
provider-backed, batched answer. Query windows remain a separate Stage 12 item.

The current desktop polish refresh also bounds compositor popup menus to the output width (up to
520 logical pixels) and elides long headers, labels, notes, and tags within their columns. The
compositor release build completed after this change. This is implementation/build evidence; the
currently running demo compositor has not loaded the rebuilt binary, so narrow-edge menu placement
still needs live review.

The video-wallpaper worker now shares control of its active `ffprobe`/`ffmpeg` child with the
player. Closing or replacing the wallpaper kills the child to unblock a pending probe or frame
read; the worker reaps it asynchronously so the compositor thread does not wait for process exit.
Local-file protocol restrictions prevent the decoder from opening network inputs outside Aurora's
observable app-network path. `cargo build --release` completed after the change. The already-running
compositor still has the prior binary, so this lifecycle behavior is implemented and
build-validated but awaits runtime review.

**Haiku clipboard bridge refresh (2026-11-12).** `BClipboard` now publishes and reads the system
clipboard's `text/plain` flavor through the appserver's existing Wayland data-device connection.
That connects Haiku text copy/paste to Aurora apps and the host clipboard when the compositor
selection is available. The presenter records keyboard press serials as well as pointer serials, so
a keyboard copy can set the Wayland selection using its own input event. Every outgoing selection
source now owns an immutable text snapshot; cancellation of an older offer can no longer free the
text used by a newer selection. The presenter and compatibility targets build; the bridge check
passes 16 assertions, and the existing Interface Kit widget suite passes. These tests use a
controlled clipboard backend, so live copy/paste between two Haiku apps and between Haiku and host
apps still needs review.
Richer Haiku-only `BMessage` flavors remain process-local. `StartWatching` / `StopWatching` now
dispatch `B_CLIPBOARD_CHANGED` for local commits and observed Wayland system-selection changes;
runtime watcher delivery still needs review.

**Haiku menu keyboard path (2026-11-12).** Appserver-created `BMenu` windows now request an
`xdg_popup.grab` using the initiating pointer press and install the appserver key handler on the
popup surface. Without both pieces, the menu could draw and accept pointer clicks but would not
receive keyboard navigation. Nested menus are attached to the active popup, and child grabs inherit
the serial of the keyboard or pointer press that opened them. The `iface_menu` target and full
`make build` pass; an isolated headless interaction opens File, presses Down and Return, and reports
`ITEM new_ New`. A second interaction traverses Format → Rich and reports `ITEM fmt_ Rich`; Escape
and outside-click dismissal each hide the menu while keeping the app alive. Live host-desktop review
remains part of desktop acceptance.

| workstream | current status | remaining gate |
|---|---|---|
| **Atlas** | Core code paths for stages 0–11 are present, including the publisher-scoped `ui.action@v1` service and controller receipt envelope; end-to-end agent actuation acceptance remains open; stages 0–1 are accepted, with partial scripted visual evidence and focused automated/service checks for stages 8–10. Stage 8 app-action discovery starts when **More actions…** is selected, runs asynchronously on a joined worker using a separate bus connection, deduplicates in-flight requests, and briefly caches up to 128 path results. The refreshed 135-frame reel shows the disabled **Finding actions…** row refreshing to **10 actions**, both preview surfaces selecting and decoding an interior video timestamp, and a successful `identify@v1` invocation. The walkthrough moves focus into the app-action popup, selects `identify@v1` with Down, and invokes it with Return; frame 114 visibly reports `completed identify@v1 (org.aurora.magick)`. Atlas also publishes a selected-item `preview-frame` action that accepts an optional bounded `at_seconds` value and decodes only through the isolated media provider. The 135-frame walkthrough invokes it through `surface.list@v1` and `ui.act@v1` at 1.25 seconds; the controller returns its read receipt and Atlas changes the status to **Video frame ready** after decoding. Popup keyboard selection and action dispatch are verified; live action use remains open. Approval events now carry a gateway call ID end to end, so the agent gateway associates a prompt with its originating tool call instead of guessing from matching app, verb, and arguments; the ID is informational and is not an authorization input. These scripted states are visually recorded; live review remains open. Host-file drops have a context-menu revoke path bound to the calling window; failed unmounts remain tracked and retryable, while preview, release, and teardown serialize per drop. The compositor DnD integration suite covers real host Wayland drag transport, approved and denied grants, and host-path redaction. `harness/atlas-drop-review` now runs a host pointer drag through directory approval, captures the actual compositor-drawn trusted overlay, approves it, browses the directory, approves isolated image decoding, and releases both grants. Live review with a physical pointer and user files remains open. Stage 11 includes Atlas hint submission, a clipped selection-centered compositor bloom, and suppression while hidden, fullscreen-covered, or fully occluded. | Verify `ui.act` selection behavior and gateway approval semantics; complete live visual and interaction acceptance for stages 2–11: user-media seeking, physical host-file pointer drop approval/browse/release, Masonry density and thumbnail/cache reuse, live rubber-band selection and drag/drop, and panel-effect appearance with glass on/off and Full/Reduced/Off motion. The headless Atlas walkthrough now covers manual reorder, second-launch restoration, and manifest app-action invocation. Stage 12 remains deferred. |
| **Aurora desktop and UI** | The nested compositor, categorized Aurora and host application menus, Deskbar, window decorations, Flip 3D switcher, edge reveal, motion settings, and shader/video wallpaper paths are implemented. Interactive resize clamps windows to a 320×220 logical minimum while respecting client maxima; the window recovery action restores a usable size and placement. The nested compositor serves Wayland clients, Atlas launches in an isolated window domain, and a live compositor capture shows Atlas, the domain badge, and Deskbar. The first-party `aurora-terminal` builds with its isolated PTY/libvterm path; bounded 2,000-line scrollback is accessible by mouse wheel and Shift+PageUp/PageDown. Terminal rendering now honors ANSI bold/italic faces when available, underline/double underline, strike-through, and concealed text. Terminal drag selection and Ctrl+Shift+C/V clipboard paths are implemented; PTY output uses a bounded 1 MiB nonblocking queue drained on `POLLOUT`, and oversized paste is reported in the terminal. Sandboxed clients receive canonical, deduplicated per-user font directories as read-only mounts under `/run/aurora/fonts`; targets must remain inside `HOME` or explicitly configured `XDG_DATA_HOME`, preventing font symlinks from exposing unrelated host directories. The renderer scans these mounts alongside system fonts and now resolves default families from font metadata rather than Debian-specific file paths, preferring installed fixed-width families such as Hack. The font backend check confirms `Hack Nerd Font Mono` resolves to `/usr/local/share/fonts/h/HackNerdFontMono_Regular.ttf`; the active terminal domain can read that face, and its captured output is legible. | Review app launching, switcher cycling and pointer selection, edge reveal, decorations, resize minimum and recovery action, live user-video pause/resume across fullscreen coverage, motion settings, and terminal typing/selection/clipboard/resize/scroll/exit and ANSI styling interactively in the host desktop. Review Hack rendering in the live session. The screenshot confirms readable output, not the remaining interactions. |
| **Media and video frames** | Isolated image, PDF, and video preview paths are implemented. Quick Look starts at `duration / 2`; the Preview pane and Quick Look scrubber select any timestamp, including arbitrary frames in the middle, and **Preview frame** decodes the selected timestamp on demand. For example, set a clip's scrubber to 60% and activate **Preview frame**; at 50% it selects the midpoint. Midpoint and selected-time extraction are service-validated, including MP4 and WebM; the current 135-frame Atlas walkthrough visually shows both surfaces selecting and decoding an interior timestamp. Masonry thumbnails choose a representative midpoint automatically. To choose another frame for a gallery item, select its card and use the shared Preview pane scrubber and **Preview frame** button; per-card thumbnail override/persistence is not exposed. The bus provider bounds decoder concurrency to two workers and 64 pending requests, with cancellation for queued and in-flight work. | No extraction feature is missing for Preview/Quick Look. Live-review seeking with user media and the dropped-file approval/browse/preview/release flow. Per-card Masonry frame selection is an optional future enhancement. |
| **Network and platform** | Permissive observable egress, per-app deny profiles, Deskbar host controls, established-tunnel policy rechecks, and injectable Linux CA-bundle discovery are implemented. Proxy shutdown now closes and joins all accepted clients before the reporter's final flush. A focused test verifies a profile change closes an established CONNECT tunnel; the domain package and race-instrumented checks pass, and the full `make build` succeeds with the adapter change. CA selection honors standard host bundle-file variables and common Linux paths; explicitly configured `SSL_CERT_DIR` directories mount read-only at stable guest paths, bounded to eight. Validated certificate PEMs from hashed directory entries are also merged into the stable read-only CA bundle for curl compatibility; non-certificate PEM blocks and unrelated filenames are excluded. Synthetic `/etc` parents are restored to searchable 0755 permissions without adding other host files. The refreshed 89-check network demo verifies curl 8.23 against a SAN-matching private CA available only through the configured CA directory plus merged bundle, and OpenSSL `s_client` verifies it with the bundle disabled and the mounted directory enabled. The demo also verifies SNI mismatch refusal, network telemetry, policy revocation, and cleanup. Two claims remain explicitly unproven by design: encrypted tunnel contents and manifest verbs as a source of host grants. The same 89-check demo passes in checksum-verified Ubuntu 22.04.5 KVM using util-linux 2.37.2 and bubblewrap 0.6.1. The disposable Ubuntu container still cannot run bwrap because its outer namespace policy rejects mount setup. | Review network controls live and validate established-tunnel revocation through a real sandboxed client. |
| **Domain app installation** | App image copying uses `openat2` with `RESOLVE_NO_SYMLINKS` when available; older kernels walk from a root descriptor with `O_NOFOLLOW`. Tree copying pins source and destination directories and opens children relative to those descriptors, skips symlinks and special files (including entries replaced after directory enumeration), streams entries in batches of 128, recreates destination files exclusively so an existing hard link is never truncated, and applies intended permission bits under umask `077`. `InstallImage` now pins the final parent before creating/copying the staging tree and uses descriptor-relative exchange, rollback, and cleanup, so replacing the parent pathname cannot redirect publication. Focused domain checks cover nested files, modes, symlinks, a planted hard link, stale source-entry replacement, destination-parent replacement, successful exchange, failed-copy preservation, and fallback rollback. `go test ./internal/domain` and `go vet ./internal/domain` pass after the parent-pinning change; earlier full build and arm64 cross-build evidence remains recorded. A real Atlas registry bundle install copied the 4,161,696-byte executable with a matching SHA-256 and mode `0755`. | Validate other registry app bundles. The unsupported-platform fallback can briefly leave the destination absent and is not crash-atomic. |
| **Bare-metal compositor** | DRM probing and the launch preflight exist; the compositor has not yet completed a real display session. The DRM cursor plane now has raster shapes for pointer, move, and edge/corner resize feedback. | Run the gated session from a text VT and validate modeset, scanout, cursor-shape switching, and input. |

The detailed evidence and commands remain with each workstream below and in the linked design
documents. This table is a navigation aid, not a replacement for their acceptance criteria.

**Linux adapter smoke (2026-11-12).** On the openSUSE host, a temporary domain completed
`create → run → destroy`: the payload ran as its mapped subordinate identity, read the mounted
`/run/aurora/ca-bundle.pem`, and cleanup removed the temporary domain root. A separate
`controller/demo-attested.sh` run passed with real busd, controllerd, a headless compositor, and a
real bwrap domain: the controller's in-domain preflight was stamped by busd, and both the compositor
reply and output provenance reported `domain_source=bus` with the registered identity. This also
exercised disagreement and claim-only cases; the script reported that its manually added second
domain lacked namespace registration, as expected for that setup. Together these runs validate
real-host cgroup/namespace registration and CA-bundle visibility. Both temporary runtimes were
cleaned up. Ubuntu domain/bubblewrap execution, strict bus namespace attestation, and the full
network/TLS profile demo are verified in KVM; live network-control and established-tunnel review
remains open.

**Strict bus identity adversarial check (2026-11-12).** A fresh `bus/demo-identity.sh` run passed
on the openSUSE development host. With `--attest-domains=require`, two real sandbox domains were
admitted and identified separately; cgroup-only membership was shown as insufficient, and peers
with mismatched namespaces or ancestry were refused. The script also confirmed a legitimate
domain process remains admitted and that attestation-off mode records the documented weaker
identity. Temporary domains and daemon processes were cleaned up. This strengthens host evidence;
Ubuntu strict-attestation admission and TLS-through-profile behavior are also validated separately
in KVM; live network-control and established-tunnel review remains open.

**Ubuntu strict bus namespace smoke (2026-11-12).** A checksum-verified Ubuntu 22.04.5 KVM run
used util-linux 2.37.2 and bubblewrap 0.6.1 with a subordinate UID/GID range. busd ran in
`--attest-domains=require` mode with the domain socket, cgroup, UID, and namespace attestation
registered. `domain run` registered its live sandbox namespaces before launching the payload; a
`bus.ping@v1` over `/run/aurora/bus.sock` returned successfully. The bus log confirmed
`cgroup=ok`, `namespaces=ok`, `ancestry=ok`, and `uid=ok`. Domain and daemon cleanup completed.
This closes Ubuntu bus namespace attestation. Granted-profile TLS is recorded in the following
Ubuntu network smoke; compositor validation remains open.

**Ubuntu network-profile and TLS smoke (2026-11-12).** The full `demos/network-grants/run.sh`
passed inside the checksum-verified Ubuntu 22.04.5 VM: 89 checks across 15 steps using util-linux
2.37.2 and bubblewrap 0.6.1. A sandboxed curl verified a SAN-matching local TLS server through an
explicitly granted host with the private CA mounted by the adapter, without `-k`; OpenSSL also
verified the private root from the configured hashed `SSL_CERT_DIR`. The run covered host allow and
deny behavior, SNI mismatch refusal, telemetry, policy revocation, and cleanup. It reported two
known design limits as `UNPROVEN` (encrypted tunnel contents and manifest verbs as a source of host
grants); the demo completed successfully. Live Deskbar controls and established-tunnel behavior
with an interactive sandbox client remain acceptance work.

**Network policy and TLS smoke (2026-11-12, refreshed).** `demos/network-grants/run.sh` passed 89
checks in 15 steps using loopback servers and real sandboxed domains. It covers permissive observed
egress, per-domain name grants and refusals, raw-socket/DNS isolation, bus-stamped and isolated
connection events, log aggregation, CONNECT revocation, and TLS SNI enforcement. Curl 8.23 verifies
a SAN-matching local service using a private CA available only from `SSL_CERT_DIR`, without `-k`;
OpenSSL `s_client` independently verifies it with `SSL_CERT_FILE` disabled and the mounted hashed
directory enabled. The adapter adds validated certificate blocks from hash-directory entries to the
read-only compatibility bundle, allowing curl builds that reject the directory path itself to use
the same operator-selected roots. A focused test confirms unrelated filenames and private-key PEM
blocks are excluded. The `/etc` and `/etc/ssl` parent permissions permit the app uid to traverse the
read-only trust mounts. Two claims remain explicitly unproven by design: encrypted tunnel contents
and manifest verbs as a source of host grants. Ubuntu TLS-through-profile behavior is validated;
live Deskbar/network-policy review remains open.

### Later desktop visual-effects milestone (deferred)

The requested Glint-style compositor shader effects—soft-mask reveals, dissolves, glows, and
selection-responsive materials—remain future work. Atlas panel bloom and shader/video wallpaper
controls are implemented, but they do not constitute a general client-composable material system.
Plan this after the current Atlas and desktop live-acceptance pass: define a bounded effect contract,
GPU/refresh budgets, reduced-motion and fullscreen policies, then add the Glint shader pipeline and
quick transition presets. This work is separate from Atlas Stage 12, which remains deferred Atlas
file-manager scope.

### Atlas, the file manager: stages 0–11 implemented; live acceptance remains

The staged implementation is in the tree. See [`docs/atlas-design.md`](docs/atlas-design.md) for
the design and stage checks. The table below separates implementation from acceptance: stages 0–11
have implementation in this checkout, while only stages 0–1 are accepted. For each remaining
stage, use its visible outcome and review checklist as the acceptance gate; a build or scripted
capture alone does not close a live interaction or security check.

**Keyboard focus refinement (2026-11-12).** Tab and Shift+Tab advance the selected file within
the single file cursor in the focused Atlas list, icon, or Masonry pane and reveal it as needed,
without extending a multi-selection. This is opt-in, leaving
chooser and general-purpose lists on ordinary focus-only Tab behavior. Selection advances inside
the active file pane; at either end, focus continues through the component order from that pane.
Ctrl+Tab and Ctrl+Shift+Tab leave the collection immediately and
continue through the normal component order from its focus ring. Empty collections yield
immediately because there is no file to select. When another component owns the focus ring,
traversal likewise continues from that
component. Folder navigation that restores a different saved view transfers
focus to that active file pane only when a file pane owned focus before navigation; focus in the
tree, path bar, and toolbar stays with its owner. The focused collection handles Tab before
app-wide shortcuts, so Atlas cannot divert that contextual navigation. With no focus owner, Tab
starts at the first component and Shift+Tab at the last. `test_atlas_frame` covers forward and
backward selection and edge handoff in the list, plus empty list/icon/Masonry handoff; the focused
run passes 10,431 checks.
`harness/atlas-focus` also drives the real window key path: two Tabs leave component focus in
`files`, and Tab/Tab/Shift+Tab from `filter` advances and reverses from the current focus ring.
Both scripted checks pass. Live keyboard acceptance remains open.

**Keyboard behavior rechecked (2026-11-13).** Re-inspection confirms the focused file pane handles
plain Tab before application accelerators and advances the cursor in list, icon, and Masonry views.
At the first or last item it yields to component traversal from that pane; Ctrl+Tab leaves the pane
immediately. When the filter or another control owns the focus ring, Tab continues from that control.
Empty collections yield immediately so keyboard focus cannot become trapped in a pane with no
selectable items. This remains the intended behavior and is covered by `test_atlas_frame` plus the
`harness/atlas-focus` window-input path; live keyboard acceptance remains open.

**Masonry sort behavior (2026-11-12).** Choosing Name, Type, Size, or Modified sort while Manual
arrangement is active now clears the manual order before applying the selected sort and saving the
folder state. This prevents a visible no-op where the manual order continued to dominate the sort
comparator. The Atlas target rebuild passes; pointer review of manual reorder, persisted order, and
switching back to sorted order remains open.

**Folder-view persistence safety (2026-11-12).** Atlas now refuses to merge-write an existing
`atlas-views.json` file when it cannot be read or parsed as the expected object, preserving the
prior bytes instead of treating corrupt state as empty. During cross-window merges, only a strictly
newer local record replaces disk state; equal stamps preserve the serialized record because
equality cannot prove which copy is newer. Folder-view save failures are surfaced in Atlas's status
line, including when navigation follows the failed save. A private headless run confirmed malformed
JSON remains unchanged; the Atlas target build and `git diff --check` pass.

| stage | what you get |
|---|---|
| 0. Foundations | **Accepted.** Columns that drop rather than clip, an icon model, focus rings, motion as a table of values rather than constants at call sites. |
| 1. The frame | **Accepted.** A toolbar of icons with the location in it, columns that fit, right-aligned sizes with an em dash for folders, relative dates, zebra rows, and selection and focus drawn as three different pictures. |
| 2. Every row has a face | **Implemented; not yet accepted.** Icon kinds, special-folder marks, and link/broken-link badges; review visual consistency and edge cases. |
| 3. The sidebar is a map | **Implemented; not yet accepted.** Places, Filesystem tree, and a draggable pane constrained to the 160–360 logical-pixel design band; double-clicking its divider collapses/restores the pane. The divider is now a named, focusable separator between its panes; orientation-aware arrow keys resize it, with Shift for a coarse step and Ctrl for a fine step. Review expansion, pointer and keyboard resize behavior, and navigation. |
| 4. The keyboard and the pointer | **Implemented; not yet accepted.** Key map, type-ahead, inline rename, natural sorting, path field, and softly tinted selection bands in list, icon, and Masonry views. Tab and Shift+Tab advance the cursor within whichever Atlas file pane has focus, then yield to component traversal at either edge; an empty pane yields immediately. Ctrl+Tab and Ctrl+Shift+Tab leave the file pane and continue through the component focus order from its current focus ring. From another component, Tab continues through the focus order from that component's current focus ring. Global shortcuts yield to the filter and location fields and to inline rename, so Backspace/Delete and copy/paste keys edit text instead of navigating or acting on files. Ctrl/Shift-drag adds to the current selection; a plain band replaces it. Dragging a file row still starts the normal file-transfer gesture. |
| 5. Drag, drop and the edges | **Implemented; partial scripted review, not yet accepted.** Drag ghost and drop targets, edge auto-scroll, spring-open folders in the list, Masonry gallery, and Places tree. Masonry now auto-scrolls while dragging at its top and bottom edges and spring-opens a hovered folder after 600 ms; its drop remains routed to the opened destination. Places bookmark path resolution now runs on a joined worker; the bookmark is committed on the UI thread after validation, keeping slow removable/network paths off frame handling. The isolated `harness/atlas-drop-review` covers a host file grant/revoke and approved directory grant, browsing to its children, selecting a PNG in the Preview pane, approving the isolated decoder, rendering the thumbnail, and revoking the drop. Live pointer review remains open. |
| 6. Motion spent | **Implemented; not yet accepted.** Token-based reveals and reflow use the shared Full/Reduced/Off motion policy. The Filesystem tree's staggered row reveal and disclosure chevrons now honor the Directory motion setting; Reduced and Off settle immediately. |
| 7. Icon files | **Implemented; not yet accepted.** Isolated PNG rasterization, restricted SVG parsing, bounded asynchronous loading, and a 256-entry user cache are present. Review icon appearance and confirm out-of-root, oversized, unsupported, and unavailable-provider behavior. |
| 8. Looks like the system | **Implemented; partially captured, not yet accepted.** The light list, sort menu, presentation menu, PNG app-action menu, and ImageMagick `identify@v1` invocation were captured and checked. The 109-frame walkthrough shows registry image actions for a valid PNG under `~/Pictures` and Atlas reports the successful isolated identify result. Delayed tooltips are assigned to Atlas's toolbar navigation, sidebar, filter, view/sort, and preview controls; long tooltip text now elides within a bounded 420 px box instead of stretching across a wide window. Live tooltip timing/placement and resize-cursor behavior still need review. The compositor title follows the committed directory, using “Home” and “Filesystem” for those roots; its live behavior still needs to be reviewed. App-action discovery runs asynchronously on a joined worker with its own bus connection, deduplicates requests, and keeps a brief bounded cache. The refreshed 135-frame run captures **Finding actions…** changing to **10 actions**, opens the provider verb list, selects `identify@v1` with Down, invokes it with Return, and visibly reports successful completion in the status bar. Popup keyboard selection is verified in this isolated walkthrough; live action use remains open. |
| 9. Daily driver | **Implementation present; automated media/drop checks recorded; live interaction/security acceptance pending.** Per-folder view/selection/scroll memory, pixel scrolling, and refresh/sort cursor visibility restored by item identity in list, icon, and Masonry views; selected Preview content invalidates by file identity and version, preventing stale frames after a sort, refresh, or in-place edit; mounted Devices that refresh after mount changes; async directory reads, isolated raster/PDF/video previews, recoverable Trash, and mount-local Trash discovery are implemented. Linux directory watching uses a parent watch plus at most 512 child watches per open directory; larger or incomplete watch sets fall back to worker-side metadata fingerprints, avoiding unbounded inotify watch consumption. After an event-driven scan with an incomplete child-watch set, Atlas compares fingerprints before and after the scan and queues a follow-up refresh if a concurrent write could have escaped the snapshot. Trash restore reads `.trashinfo`, refuses overwrite, and confines mount-local restores after resolving the destination parent so an existing symlink cannot redirect data outside its volume. Trash path recognition now correctly covers XDG `Trash/files`, mount-local `.Trash-uid/files`, and shared `.Trash/uid/files`; deferred restore menu validation owns its captured folder path. Same-filesystem restore syncs both changed directories before removing its restore record; cross-filesystem restore syncs the published destination before deleting the Trash source, then syncs Trash files and records. File and directory copy/paste run on a worker with staged destination copies, byte progress, and Escape cancellation; cross-filesystem cuts preserve the complete destination copy if source cleanup is interrupted. Cross-filesystem Trash and restore copies also show progress and accept cancellation. `harness/atlas-demo` now verifies copy, Delete to Trash, and Restore end to end with byte-for-byte comparisons in its 171-frame recording. Opt-in translucent glass sidebar and isolated PDF Quick Look are implemented. Video Quick Look opens on the clip midpoint; its scrubber selects any timestamp, and **Preview frame** decodes that selection through the isolated FFmpeg service. The latest 135-frame dual-preview walkthrough captures both the Preview pane and Quick Look at the 0:02 / 0:04 midpoint, moves each slider to 0:03 / 0:04, and captures the returned isolated frame. It also captures the app-action row changing from **Finding actions…** to **10 actions** in the same menu, opens the registry verb list, selects ImageMagick `identify@v1` with Down, and invokes it with Return; frame 114 shows Atlas reporting completion. File-open and app-action failures now retain the controller's structured error code and detail in Atlas's status message, so a missing grant or unavailable app has a specific explanation. Synthetic MP4/WebM and real MP4 service checks cover midpoint and explicit seeking. Live seeking with personal media and dropped-file browse/release remain open. `harness/atlas-drop-preview` additionally verifies controller-owned drop approval and denial, isolated timestamped decode, reply path redaction, and release through the bus, but does not simulate pointer drag/drop. Atlas's host-drop status now calls access temporary and read-only and explains that any granted row can revoke the whole multi-file drop. Failed unmounts remain tracked for retry, and per-drop locking prevents preview/release/teardown races. Full live UI acceptance remains open. |
| 10. Masonry browsing | **Implementation present; geometry, local reorder, external-drop routing, settings merge, and cache-helper checks pass; partial visual review recorded.** Responsive shortest-column layout, density, Name/Type/Size/Modified sort, motion-aware reflow, virtualization, rubber-band selection from whitespace with a softly tinted live selection plate, card drag/drop, edge auto-scroll, spring-open folder targets, and isolated image thumbnails plus representative video frames for authorized `~/Pictures` and `~/Videos` media. Gallery thumbnails now have an asynchronous, version-keyed disk cache with separate image/video namespaces from theme icons; failed media decodes can retry after a bounded three-second cooldown without spinning each frame; media-cache checks cover restart-style reuse, changed metadata, output-size separation, hash collisions, corrupt files, symlink refusal, and eviction limits. The cache now creates its nested directory chain on first use and makes the media leaf private. Icon-only cards use smaller responsive icons and shorter kind-based proportions; actual thumbnail cards retain their media aspect ratio. Manual ordering can be toggled, reordered by dragging cards, and persists by identity per folder; dragging a multi-selection within the gallery moves the selected cards as one block while preserving their order, and dropping it on open canvas appends it. `harness/atlas-demo` now drags a card ahead of another, asserts the saved identity order, starts a fresh Atlas process, and captures the restored Masonry presentation/order. Accepted drops onto open gallery space show a full-panel destination outline; drops onto folder cards route to the file move handler instead of being treated as a reorder. Atlas opts into an app-scoped persistent XDG config tree; each new window domain mounts the same app config while keeping home/data/cache private. Saves lock the shared config directory; folder records merge by recency and Places bookmarks merge independent additions/removals. Remaining review: Masonry density, live rubber-band selection and drag/drop, visible image/video thumbnail/cache reuse, and hands-on interaction. |
| 11. Context aware panel effects | **Implemented; live visual/performance review pending.** Atlas sends privacy-bounded view, media-count, and selection-center hints; the compositor applies a clipped, selection-centered bloom behind the active panel, honoring theme policy and Full/Reduced/Off motion, with suppression while hidden, fullscreen-covered, or fully occluded. Operators can configure enable, strength, and region size in Effects settings. |
| 12. Deferred file-manager extensions | **Deferred.** Chronicle-style provenance views and broader search/query workflows remain separate product scope; they are not required to close the implemented Atlas stages. |

**Status summary (reconciled 2026-11-13).** Atlas implementation milestones 0–11 are complete in the checkout; stage 12 is explicitly deferred. Acceptance is separate: stages 0–1 are accepted; stage 8 has partial visual evidence; stages 9–10 have automated checks and partial visual evidence; stage 11 awaits live visual/performance review. The latest 135-frame capture shows the loading row refreshing in place to **10 actions**, midpoint and interior-frame previews in both preview surfaces, and a successful keyboard-driven `identify@v1` invocation. Frame 114 visibly reports `completed identify@v1 (org.aurora.magick)`. A fresh `make build` and live isolated Atlas launch were captured on 2026-11-13 at `/tmp/aurora-atlas-live.png`; this confirms the rebuilt compositor, Deskbar, dock, and Atlas window are presented together, but does not close live interaction acceptance. The remaining Atlas work is hands-on visual, interaction, and security acceptance listed in the stage rows: personal-media seek review, host-drop approval/browse/release, Masonry density, visible thumbnails/cache reuse, live drag/drop and selection interactions, and panel-effect review. The asynchronous fallback directory watcher also needs live review on large and remote filesystems. Per-folder settings use the manifest's explicit `persistent_config = true` opt-in, so same-app windows share Atlas config while Home, data, cache, socket, and process identity remain per-window.

**Video frame extraction:** implemented and service-validated. To choose a frame in the middle, open the video in Quick Look or the Preview pane, move the scrubber to **50%**, then activate **Preview frame**. You can choose any other point too—for example, **60%** is just past halfway. Decoding happens on demand, not during each scrubber movement. Selection is by timestamp, so variable-frame-rate video may return the frame at or immediately before that time rather than the exact frame-count midpoint. Synthetic MP4/WebM and real MP4 checks, plus the Atlas walkthrough, cover midpoint and interior timestamps. Masonry cards use an automatic midpoint representative; select a card and use the shared Preview pane when you want another frame. Only hands-on scrubber review with personal media remains.

Stage 11's panel-effect path is implemented and awaits live visual/performance review. The desktop wallpaper pauses under opaque fullscreen content; shader time, video playback, and the one-shot desktop reveal clock suspend until it is visible again, so a hidden reveal does not keep scheduling frames or jump ahead. Atlas panel effects have the surface-scoped declaration and validation seam, policy events for newly bound clients and deduplicated updates after theme changes, and client hints for the active view, aggregate media counts, and normalized selection center. When theme policy permits and motion is not Off, Atlas renders its active list, icon, or Masonry content background with alpha; the compositor adds a clipped, selection-centered bloom using the existing glass blur or a separate scene snapshot. Motion Off, desktop-hidden, and fullscreen-covered states skip the effect; fully covered panels also skip it using later windows' opaque regions. Coverage checks exercise full, partial, and adjacent-window occlusion. The Effects settings page exposes enable, strength, and panel-region size; the existing Motion page governs Full/Reduced/Off behavior. The presenter suppresses identical hints, and the protocol carries no paths or names. Stage 12 remains deferred. The current Atlas acceptance pass is stages 2–11.

Recorded live checkout evidence (2026-11-11): `cmake --build kits/build --target atlas -j4` and `cargo build --release` in `compositor/` both passed. The rebuilt Atlas binary was timestamped 2026-11-11 21:54; the compositor release binary was timestamped 21:59. In that review session, `harness/atlas-demo --live` launched Atlas through controllerd as isolated domain `win-atlas-94e29c38-6073be`, with its declared Wayland grant. The synthetic clip was staged in private `~/Videos` and `~/Pictures` folders and as a separate read-only drop at `/run/aurora/drops/1/review.mp4`. The 1856×1160 capture at `/tmp/aurora-milestone-live.png` showed Atlas mapped in its isolated window, its private Home contents, the Deskbar application menu, and the bottom dock. This confirms rendering and launch at that time; it does not close hands-on interaction, user-media, or drop-approval acceptance gates. `git diff --check` passed for that recorded refresh.

After the asynchronous context-menu lookup change, `cmake --build kits/build --target atlas -j4` passed and the prior Atlas window was stopped. Controllerd launched the rebuilt Atlas into the still-running nested compositor as `win-atlas-94e29c38-83e699`, isolated with its declared Wayland grant. The settled 1856×1160 capture at `/tmp/aurora-after-menu-settle.png` visually confirms one mapped Atlas window, its domain badge, Deskbar, and dock. It confirms the new binary is running in the compositor. The earlier headless walkthrough confirms the ready app-action row and invocation; the later 105-frame delayed run records the pending row at frame 76, the enabled row at frame 77, and subsequent verbs. Live interaction review remains open.

**Live review refresh (2026-11-11).** After rebuilding the `atlas` target with
`cmake --build kits/build --target atlas -j4`, the prior Atlas domain was stopped and a fresh
controller launch was opened inside the still-running nested compositor. The new isolated domain
is `win-atlas-94e29c38-80384a`; its private `~/Pictures/review.mp4` and `~/Videos/review.mp4` fixtures
are seeded, and `/run/aurora/drops/1/review.mp4` is mounted read-only for dropped-file review. This
confirms the updated binary launches through controllerd and that the review fixtures are attached.
The same refresh includes cleanup of stale PNG-icon queue entries when pre-provider path/cache
validation fails, preventing failed icons from exhausting the bounded eight-item queue; canceled
work now leaves its pending slot without recursively taking the gate lock. The terminal session
and remaining Atlas visual/interaction/security checks still require hands-on review.

The latest Atlas icon pass moves theme-index loading, path canonicalization, file-version checks, PNG cache lookup, SVG file reads, and restricted vector parsing off the drawing thread. The index parser reads at most 65,537 bytes to enforce its 64 KiB limit before parsing. Theme index read/parse also runs on a joined worker; inability to start it, or malformed/unavailable optional theme data, leaves procedural icons available. Visible icon work remains demand-driven and bounded to eight active jobs; scrolled-away work is canceled or ignored. Atlas theme-icon draws use decoded PNG pixels or immutable parsed SVG data from memory. The toolkit retains a legacy path-based SVG option for other callers. `cmake --build kits/build --target atlas -j4` succeeds after this change and `git diff --check` passes. No tests were added or run for this pass; SVG visual/security acceptance remains open.

On 2026-11-11, `harness/atlas-demo` produced a 78-frame controller-launched walkthrough; the isolated launch succeeded. Its light-scheme run was visually checked for the list, sort menu, presentation menu, and Masonry cards. The popup menu surface pixel matches the light `Env.surface` color (`#EDEEF1`), with the light content surface at `#FCFCFD`; the harness forwards `AURORA_UI_SCHEME` into its temporary app wrapper so both schemes can be reviewed. After reducing the Masonry icon-only card icon cap from 76 px to 48 px and shortening fallback card proportions, the dark card layout was visually checked. Raster thumbnail cards keep their media aspect ratios. A fresh 54-frame walkthrough was captured on 2026-11-11 and encoded successfully as a 1050×656 MPEG-4 plus GIF at `/tmp/atlas-current-review.uyBx1o/`; it covers toolbar, tree expansion, presentation menu, preview pane, text preview, context menu, sidebar navigation, and divider drag. The capture includes the full desktop composition. The current review session launched Atlas through controllerd with `isolated: true`, an attested `win-atlas-…` identity, and only the declared Wayland grant. Controllerd and the nested compositor both use the harness's private `/tmp/.../bus.sock`; the four-second synthetic review clip is mounted read-only at `/run/aurora/drops/1/review.mp4` in that window domain. A compositor-side capture at `/tmp/atlas-live-current.png` visually confirms the mapped Atlas frame, window-domain badge, Deskbar app row, and one declared grant. The capture confirmed the mapped window and grant presentation; it did not verify scrubber interaction, host-file pointer drop, media approval/preview, or UI-triggered release. Those live acceptance items remain open. The controller derives domain-published surface grants from the validated manifest rather than trusting the app payload; `go test ./internal/service` passes. Stage 10's narrow-width geometry and hit-testing checks pass.

Video frame selection is implemented end to end. Quick Look starts at the clip midpoint (50%); the timeline can select any timestamp, including any interior point, and **Preview frame** decodes that chosen position. To select the middle frame, use 50% and activate **Preview frame**; to choose another moment, move the scrubber anywhere else and activate it. Scrubbing alone does not repeatedly invoke FFmpeg. The selected/requested timestamp is now displayed to milliseconds, matching the scrubber and full-precision decoder request. On a 2-second clip, selecting 1.2 seconds (60%) returns a distinct frame. The isolated FFmpeg demo passes synthetic MP4 and WebM midpoint/seek checks; the real-clip check passed with a 30.2067 s 1080p MP4, decoding the midpoint at 15.103333 s and a distinct selected frame at 22.655 s (75%). Controller drop-preview checks cover exact read-only access, timestamp forwarding, denial without decoder execution or host-path leakage, safe release, and continued release of unrelated drops during an in-flight decode. The targeted invoke and service package suites pass. The new `harness/atlas-drop-preview` integration check uses the compositor's private drop-socket protocol to verify allow and deny decisions from separate controller-launched Atlas windows, selected-frame decode, reply path redaction, and bus-mediated drop release. This validates the controller and bus flow; it does not simulate a host pointer drag. The headless Atlas harness puts its clip in a fixture `HOME` under `~/Videos` and `~/Pictures`. Its latest 135-frame walkthrough captures a 50% midpoint and a later selected timestamp in both the Preview pane and Quick Look; **Preview frame** returns the selected frame. It captures the pending-to-ready app-action row and a keyboard-driven ImageMagick identify invocation; frame 114 shows the completion status. Live mode copies the clip into the launched window's private data at those same locations for the ordinary media and Masonry paths, then mounts a separate read-only copy at `/run/aurora/drops/1/review.mp4` to exercise the host-drop preview route. The current live review window was also staged with local copies in its private `~/Videos` and `~/Pictures` folders. Remaining work is acceptance: review seeking with personal media in the live Atlas scrubber/Quick Look, exercise host-file pointer drop approval/browse/release and dialog presentation in the UI, and complete the visual/interaction checklist for stages 2–10. These are hands-on validation items; midpoint/seek extraction is not a missing implementation milestone.

**Current review queue (2026-11-12).** Atlas acceptance remains: visual and interaction review for stages 2–8; seek personal video in Quick Look and the Preview pane; review the host-drop approval overlay and repeat browse/preview/release in the live UI; review Masonry density, thumbnail/cache reuse, live rubber-band selection and drag/drop; and review panel bloom with glass on/off and each motion mode. The scripted Masonry walkthrough now covers identity reorder and restoration after a fresh launch. Aurora desktop acceptance remains: app launching, switcher cycling/pointer selection, edge reveal, decorations, safe resize minimum/recovery, live user-video pause/resume across fullscreen coverage, motion settings, and terminal typing, selection, clipboard, resize, scroll, and exit. Video midpoint and arbitrary-time extraction are implemented; only live scrubber review remains. Stage 12 remains explicitly deferred.

**Live compositor visibility check (2026-11-12).** A fresh capture from the running review compositor confirms one controller-launched Atlas window with its per-window domain badge and a Deskbar Atlas entry. An extra comparison launch was stopped and the desktop returned to the original single Atlas window. This verifies launch visibility and cleanup only; it does not close the remaining interaction, drop-security, or visual acceptance items above. Capture: `/tmp/aurora-atlas-roadmap-review.png`.

**Switcher pointer stability refresh (2026-11-12).** Aero Flip pointer hit testing now uses the current interpolated card positions and depth, while deriving clickable widths from the keyboard-selected deck poses instead of the changing hover yaw. The hover hinge therefore cannot shrink its own hit target as it rotates, while card order and on-screen positions remain unchanged. `cargo build --release` passes. Pointer selection still needs live review in the compositor.

**Terminal mode-tracking fix (2026-11-12).** The vterm screen layer owns libvterm's state callback table, so terminal properties such as DEC bracketed-paste mode must be observed through `VTermScreenCallbacks::settermprop`. Aurora Terminal now uses that screen callback to keep its bracketed-paste state synchronized without replacing the screen's rendering callbacks. A PTY integration test launches a child that enables bracketed paste, verifies the session delivers the complete start marker, multiline payload, and end marker, and checks the child's acknowledgment. The parser and PTY tests pass, and the `aurora-terminal` target builds. Live typing/paste review remains open.

**Registry bundle install smoke (2026-11-12).** The built Haiku Browser bundle was installed through the controller's real `CLI.InstallImage` into a temporary domain store. The check verified the in-domain executable path, copied manifest, matching source/installed executable SHA-256, and executable mode. It exercises image copying and publication without starting a sandbox or changing the live desktop; other registry bundles and actual launched-window review remain open.

**Nested bundle executable install (2026-11-12).** `CLI.InstallImage` now detects when the manifest executable is already inside the app directory, leaves it at that relative path in the image, and verifies the staged entry through the pinned staging-directory descriptor. This avoids a duplicate basename collision and preserves nested manifest paths. The focused domain regression test verifies the returned `/domain/data/app/bin/atlas` path, executable contents and mode, and absence of a duplicate root binary; `go test ./internal/domain` passes. The external-executable installation path remains covered by the existing Atlas image test. Validation against additional built registry bundles and launched-window review remain open.

**Atlas icon-worker failure handling (2026-11-12).** The bounded asynchronous PNG/SVG theme-icon workers now reserve their joinable-thread tracking slot before launch and recover from thread-start or per-job exceptions by clearing the matching pending request. PNG provider-completion exceptions also clear their request state. The Atlas target builds; runtime review of theme loading and visual behavior remains open.

**Atlas raster-icon cache bound (2026-11-12).** The toolkit's process-wide raster cache now uses a 16 MiB least-recently-used budget across size, scale, and pane-palette variants, freeing evicted surfaces. Including the pane RGBA fixes stale link-badge plates after theme palette changes. An oversized one-off icon is rasterized temporarily and does not evict the useful cache. `cmake --build kits/build --target atlas -j4` and `git diff --check` pass; resize/revisit and palette-change behavior still needs live review. No tests were added or run for this change.

**Milestone wording clarification (2026-11-12).** “Milestones 0–11 implemented” describes code present in the checkout, not completed live acceptance. Stage 12 is deferred Atlas scope. Video frame extraction needs no additional implementation: the Preview pane and Quick Look let the operator select an arbitrary timestamp with the scrubber and request it with **Preview frame**; 50% is the temporal midpoint. Service checks and the scripted Atlas walkthrough cover midpoint and interior frames, while personal-media seeking and dropped-file presentation remain live acceptance items. Masonry uses an automatic midpoint thumbnail. A selected gallery video can be sought in the shared Preview pane; only per-card thumbnail override/persistence is absent. The cross-distro adapter now uses parent-controlled `newuidmap`/`newgidmap` setup instead of util-linux's `--map-users` option. Checksum-verified Ubuntu 22.04.5 KVM runs complete a full subordinate-UID `domain run` payload, strict bus namespace attestation, and the 89-check network-grants demo with Ubuntu's util-linux 2.37.2 and bubblewrap 0.6.1; live review of the network controls remains open.

**Code refresh (2026-11-12).** Atlas now restores the selected item's row into view after refresh or sorting in list, icon, and Masonry modes; the Atlas target build completed after this change. The compositor now reserves the Deskbar's right-side strip when placing and constraining windows, addressing the Modified-column overlap seen in the previous live capture; the release build completed. Neither change closes its live review gate: check selection visibility after a sort/refresh and capture the rebuilt compositor with Atlas freshly mapped. The current demo was left running because a host drag was in flight. No milestone was promoted to accepted based on compilation alone.

**Atlas walkthrough refresh (2026-11-12).** `harness/atlas-demo` completed a 135-frame headless recording at `harness/atlas-demo-out/atlas.mp4` with a GIF companion. Captures show the Preview pane and Quick Look at the clip midpoint and a later selected timestamp. The app-action row reaches **10 actions**, opens the registry verb list, and invokes ImageMagick `identify@v1` with Down and Return; frame 114 visibly reports `completed identify@v1 (org.aurora.magick)`. Popup keyboard selection is verified in this isolated walkthrough after correcting the Wayland popup grab to use the initiating pointer-press serial. Live seek review with user media and host-file drop approval/browse/release also remain open. Video frame selection itself is implemented: 50% selects the temporal midpoint; the scrubber can select other timestamps, then **Preview frame** decodes on demand.

**Drop-preview integration refresh (2026-11-12).** `harness/atlas-drop-preview` passed twice against its own temporary bus, controller, and headless compositor. It verified separate allow and deny decisions, an isolated timestamped frame result, host-path redaction, and service-mediated release in both cases. This confirmed the controller and bus route. The later `harness/atlas-drop-review` now separately proves a host pointer directory drop, trusted overlay presentation through the explicit demo-only compositor dump, approval, browse, decoder approval, and release. Physical pointer interaction and user-media review remain acceptance items.

**Powerbox approval clarity (2026-11-12).** The compositor's trusted approval panel now detects drop grants from their controller-provided `(powerbox)` grant records and explains the access mode (read only or read and write) and lifetime (mounted for this window, explicitly releasable in Atlas, removed when the window closes). It does not infer the grant type from app-provided arguments, and ordinary manifest approvals do not receive this copy. Existing per-path rows and keyboard-only trusted decisions remain unchanged. Focused panel tests cover read-only/read/write wording space and ensure normal approvals do not claim drop lifetime. The rebuilt release compositor's `--dump-overlay` captured the actual directory-drop prompt at `/tmp/atlas-drop-review-overlay-current/directory-approval-overlay.png`; visual review confirmed the scope summary, window lifetime, exact granted path, bus-attested domain, and allow/deny controls all fit in the panel.

**Settings tab-strip fit (2026-11-12).** The full compositor test run exposed the Keyboard tab's hitbox extending 46 logical pixels past the 600-pixel Settings panel. Settings tabs now share the available row width equally and clip labels within each target, keeping every page reachable without allowing a hitbox outside the panel. The deterministic layout test checks all page tabs remain present, non-zero, and inside the panel; `cargo test --bin aurora-compositor` passes all 240 tests after the correction.

**Fresh drop-preview run (2026-11-12).** Re-ran `harness/atlas-drop-preview` from the current checkout; it exited 0. The allow branch mounted the clip, returned an isolated timestamped decode with no host path in the result, then released the drop through Atlas's service. The deny branch refused decoding without leaking the host path and also released its drop. This is integration evidence for the controller-owned permission/decode/release flow; trusted-dialog appearance and pointer acceptance are covered separately by the fresh `atlas-drop-review` run. Both walkthroughs use temporary services and do not disturb the live review compositor.

**Build refresh (2026-11-12).** `make build` completed successfully into `build/bin` from the current checkout. This confirms the compositor, toolkit/Atlas, terminal, controller, and adapter build targets remain compatible with the present workspace changes; it does not close live interaction acceptance. The nested review compositor remains on its already-running binary, since the host Wayland session exposes no targeted input surface here and its session was left undisturbed.

**Linux user-namespace compatibility refresh (2026-11-12).** Ubuntu 22.04 runtime probing showed that its util-linux rejects `unshare --map-users`. The adapter now stops a child in a user namespace, installs the host-user plus subordinate UID/GID ranges through `newuidmap`/`newgidmap`, and resumes it without adding descriptors that could interfere with bubblewrap's info/block pipes. `go build ./...` and the full `make build` pass. An isolated host smoke completed a mapped `id` payload, wrote/read a file, and destroyed the domain. Ubuntu 22.04 util-linux 2.37.2 gets through mapping and bubblewrap; the disposable container still rejects bubblewrap's mount setup even with container-scoped `CAP_SYS_ADMIN`. Checksum-verified Ubuntu KVM runs now validate the full domain run and cleanup, strict bus namespace attestation, and the network/TLS profile flow.

**Linux CA-directory portability (2026-11-12, refreshed).** Network-enabled domains preserve an explicitly configured host `SSL_CERT_DIR` across `--clearenv`: the adapter validates and canonicalizes at most eight entries, mounts each read-only beneath `/etc/ssl/aurora-certs/dirs/`, and sets the guest variable to those stable paths. It also copies only validated certificate PEM blocks from OpenSSL hash entries into the compatibility CA bundle, excluding private-key blocks and unrelated filenames; this gives curl 8.23 the same roots through `SSL_CERT_FILE`. CA bundles remain read-only at `/etc/ssl/cert.pem`; the sandbox's synthetic `/etc` and `/etc/ssl` directories have searchable permissions while containing only explicitly mounted public configuration/trust files. The provider is optional alongside the existing CA-bundle interface, so injectable bundle-only providers keep working. The runtime warning recognizes a configured CA directory when no PEM bundle is available. `go test ./internal/dom -count=1`, `go build ./...`, and the refreshed 89-check network demo passed; the demo independently verifies OpenSSL with the bundle disabled, then verifies curl without `-k` using the same CA available only from the configured directory. Ubuntu KVM validation also passes for domain execution, namespace attestation, and network/TLS profiles.

**App bundle staging (2026-11-12).** The focused domain regression test covers an
executable nested inside its app bundle; installation preserves the nested relative path rather
than copying it to the app root, and validates the staged file under the pinned source directory.
`go test ./internal/domain`, the controller build, and `git diff --check` passed. Linux CA trust
and sandboxed curl verification are recorded in the refreshed CA portability note above.

**Window-stop teardown (2026-11-12).** `registry.stop@v1` first cancels each launch and waits against one five-second deadline. If sandbox processes remain, it calls the Linux adapter's `terminate` command to empty each domain cgroup using the atomic `cgroup.kill` control, then waits two more seconds for teardown. The adapter does not signal PIDs copied from `cgroup.procs`, avoiding PID-reuse races; if atomic termination is unavailable, the controller returns `stop_timeout` with domain names instead of claiming success. Adapter and controller builds pass; runtime verification of a deliberately slow sandboxed child remains open.

**Atlas drop polish (2026-11-12).** When browsing a host drop, Atlas now clears an active filter and turns on session-only hidden-file visibility if the dropped entry is a dotfile, so the selected grant is visible after the asynchronous directory scan. Completion callbacks now receive scan errors: a failed drop browse reports that the temporary grant remains but the location could not be opened, and folder rename/new-folder flows no longer leave a stale opening or edit state after scan failure. The Atlas target builds successfully. The live host-drop approval, browse, select, and revoke path still needs hands-on review.

**Multi-item Atlas drops (2026-11-12).** A multi-file drop mounts each item in its own numbered directory. Atlas now opens the shared Temporary Access root and focuses the first numbered folder, making sibling grants visible instead of leaving them hidden behind the first item's directory. If any dropped name is hidden, Atlas enables session-only hidden-file visibility so it remains browsable. Live multi-item approval, navigation, and revocation review remains open.

**Per-folder presentation and selection (2026-11-12).** The Presentation menu now saves List/Icon/Masonry mode, Masonry density, and manual-arrangement toggles immediately to the current folder's remembered state. Both manual-arrangement menu entry points also restore the cursor and selected files by identity after the sort changes, so a toggle cannot leave destructive actions aimed at stale row indices. The parallel sorting menu already persisted these changes; both entry points now behave consistently across Atlas window restarts. The headless Atlas walkthrough now verifies Masonry reorder and restoration on a fresh process; hands-on review of density, selection, and live pointer interactions remains open.

**Slow-filesystem Atlas teardown (2026-11-12).** The main directory reader, sidebar tree expander, and mounted-device watcher now keep worker state independently of Atlas's window. Shutdown gives each worker 50 ms to finish, then detaches any still blocked in a filesystem syscall; callback gates reject later results, and queued Atlas UI updates use weak activity/generation checkers. This prevents slow or unresponsive network mounts from blocking Atlas window destruction indefinitely; an in-progress syscall and its worker can remain until the filesystem responds. The Atlas and frame-check targets compile; remote-filesystem close behavior still needs runtime review.

**Atlas resize-cursor refresh (2026-11-12).** The list-column resize cursor now derives from the current pointer position and laid-out header edges instead of the last hover event's cached grip. This keeps the cursor accurate when columns or layout move under a stationary pointer; the Atlas target builds successfully. Pointer behavior still needs live review.

**Directory watcher fallback check (2026-11-12).** `DirectoryReader` now offers an explicit polling policy for filesystems whose event stream is unavailable or unreliable; automatic mode remains the default and keeps the 512-child inotify cap. The Atlas frame check exercises an in-place file edit in polling mode and confirms the worker-side metadata fingerprint publishes a refreshed snapshot. `test_atlas_frame` passes and the Atlas target builds. This validates the fallback path in isolation; live review on a large or remote filesystem remains open.

**Shared media-provider cancellation check (2026-11-12).** Preview generations are now process-wide
unique across selection coordinators. This prevents one window's cancellation from cancelling a
second window's request when both use the same asynchronous media provider. The focused
`test_preview_provider` contract check passes; live Masonry/cache and multiple-window media review
remain part of Atlas acceptance.

**Build refresh (2026-11-12).** `make build` completed successfully into `build/bin` after the latest Atlas drop-selection and scan-error changes, including the toolkit's vterm terminal target. `go build ./...` in `adapter/linux` also completed after the user-font mount confinement and mount-deduplication changes; `git diff --check` passes. These checks verify compilation and whitespace only. The live compositor still runs the earlier binary and has an attached host drag client, so this build was not relaunched into that session and does not close the live interaction gates above.

**Surface-action integration refresh (2026-11-12).** Publisher-routed `ui.act@v1` success now uses the controller receipt envelope expected by the compositor header, with the window's reply preserved under `result`. The controller service suite verifies this through a controller-launched window peer; the gateway suite verifies profile-filtered tool exposure, path confinement, exact publisher routing, receipt/result preservation, and audit events. Both focused suites pass. A fresh `make build` also completed into `build/bin`; no compositor restart was attempted while the existing live demo had an active host drag. Live action clicks and gateway profile review remain acceptance work.

**Current Atlas walkthrough refresh (2026-11-12).** `harness/atlas-demo` completed 135 scripted frames into `harness/atlas-demo-out/atlas.mp4` and `atlas.gif`. Captures show the Preview pane and Quick Look selecting and decoding an interior video timestamp, plus the app-action menu reaching **10 actions**. The walkthrough navigates the popup with Down and invokes `identify@v1` with Return; frame 114 shows `completed identify@v1 (org.aurora.magick)`. It also resolves Atlas’s publisher from `surface.list@v1`, calls `ui.act@v1` for `preview-frame` at 1.25 seconds, and captures Atlas reporting **Video frame ready** at frame 83. The popup now uses the initiating pointer-press serial for its Wayland grab, which lets keyboard navigation reach the popup reliably. This is isolated scripted evidence; user-media seeking and live compositor acceptance remain open. The isolated `demos/drag-drop/run.sh` also passed 29 checks across six steps, including bidirectional text, HTML, URI and PNG clipboard transfer and domain path redaction; it does not exercise Haiku `BClipboard` keyboard-copy serial behavior.

**Fresh scripted Atlas review (2026-11-12).** Re-ran `harness/atlas-demo` against the current checkout; it exited successfully after recording all 135 frames at `harness/atlas-demo-out/atlas.mp4` and `.gif`. I inspected the pane and Quick Look captures: both show the synthetic four-second clip at its initial 2.000-second midpoint, then at a later interior timestamp (2.878 and 2.988 seconds respectively), followed by the **Preview frame** action. Frame 83 reports **Video frame ready** after the controller-routed request at 1.25 seconds, and frame 114 reports successful `identify@v1`. This confirms the scripted scrubber-to-decode path in both surfaces, not the exact slider target as a user interaction; personal-media seeking and live desktop acceptance remain open. The existing nested compositor was not changed.

**Fresh Atlas verification (2026-11-12).** `make build` completed into `build/bin`, then `harness/atlas-demo` completed all 135 frames against that build at `/tmp/atlas-postbuild-20261112/atlas.mp4` and `.gif`. It captured the midpoint and later-time frame in both preview surfaces, the publisher-routed 1.25-second frame request, app-action discovery, and successful keyboard invocation of `identify@v1`. The latest rerun likewise completed all 135 frames after the drop-selection and scan-error changes. A separate `harness/atlas-drop-preview` run passed its allow/deny, timestamped isolated decode, path-redaction, and release checks. `make build` passes on the current checkout. Live personal-media seeking and pointer-driven drop review remain acceptance items.

**Toolkit verification refresh (2026-11-12).** A previous `cmake --build kits/build -j4` and 65-check CTest run established the toolkit baseline. Since that run, the Task capture rule was strengthened to check the worker callable; completion and failure callbacks are deferred onto the owning window loop and protected by its lifetime token. Unhandled worker exceptions are logged instead of escaping a thread and terminating the process. Atlas Trash, restore, paste, and app-action lookup failures now restore their in-progress state; file operations refresh after unexpected failure in case the worker made partial progress. Completed Task worker threads are reaped on the UI loop instead of retaining joinable thread resources until the window closes; Atlas also cancels any active file operation, stops async producers, and joins its tasks before captured UI state is destroyed. Long-lived window-owned threads remain joined at teardown. Atlas's focused file pane handles Tab and Shift+Tab by advancing and revealing its selection, then yields at either edge to component focus order from the current owner; Ctrl+Tab and Ctrl+Shift+Tab leave the collection immediately. A fresh headless interaction selected Documents, advanced to Music with Tab, switched to icon view, and advanced to Pictures with Tab while keeping the focus ring on the file pane. `cmake --build kits/build --target test_atlas_frame -j4` succeeds and `kits/build/ui/test_atlas_frame` passes 10,431 checks, including forward/backward selection, list edge handoff, and empty-view handoff. File watching, Atlas operations, and UI feedback durations are centralized in `kits/ui/timing.h`; test synchronization waits are excluded from the product timing rule. The `atlas_surface` contract includes all six actions, including `preview-frame`, and the split pane collapse test verifies a full collapse. This is code-level evidence; live pointer, personal-media, host-drop, and performance acceptance remain open as listed below.

**Latest rebuilt Atlas walkthrough (2026-11-12).** A fresh `make build` completed, followed by `ATLAS_DEMO_OUT=/tmp/atlas-goal-full-build harness/atlas-demo` against the rebuilt `build/bin` artifacts. All 135 scripted frames completed at `/tmp/atlas-goal-full-build/atlas.mp4` and `.gif`, including midpoint and later-time extraction in Preview and Quick Look, the 1.25-second controller-routed frame action, app-action discovery and `identify@v1`, Places navigation, and divider dragging. This refresh confirms the current source still passes the scripted route; it does not close the live interaction acceptance items above. The existing nested compositor sessions were left running.

**Fresh live composition capture (2026-11-12).** A read-only `aurora-capture` request against the existing nested compositor wrote `/tmp/aurora-live-acceptance-review.png` (1856×1160). The inspected frame shows Atlas mapped with its per-window identity badge, Places/sidebar, all six published actions and the manifest-grant chip, beside the Deskbar and dock. The Deskbar no longer overlaps the Modified column. This closes the current render/composition check for that live session; it does not test pointer input, switcher/edge-reveal transitions, video seeking, drops, terminal interaction, or settings. No compositor was restarted.

**Live multi-app desktop capture (2026-11-12).** A fresh read-only capture of the still-running review session is available at `/tmp/aurora-goal-review-current.png` (1856×1160). Atlas, Aurora Terminal, and Haiku Browser are all mapped in their per-window domains; the applications menu, dock, Atlas action strip, and window frames are visible together. Initial placements cascade so each window's title bar remains reachable. This confirms multi-app composition only; terminal typing, font rendering, app launching, and switcher operation still need hands-on acceptance.

**Current desktop recapture (2026-11-12).** A read-only capture of the active nested compositor at `/tmp/aurora-current-desktop.png` (1856×1160) confirms Atlas, the Deskbar application list, dock, Aurora Terminal, Haiku Browser, and the Haiku menu client remain mapped together. Atlas shows its per-window identity and grant strip; the terminal and Haiku windows are also present in the Deskbar. Deskbar currently groups by app id and window domain to preserve per-domain telemetry and controls, so two Terminal windows in distinct `win-terminal-*` domains appear as separate rows despite sharing an app label. This is composition evidence only and does not close pointer, keyboard, scrolling, switcher, or terminal interaction acceptance. The current session was left untouched.

**Nested desktop demo refresh (2026-11-12).** Replaced stale `winit: window`, `deco: layout`, Deskbar-row, and approval-queue log assertions in `demos/nested-desktop/run.sh`. The demo now confirms the separate nested socket and host window, captures the nested desktop before and after launch, and requires a meaningful rendered pixel change and nonblank output. The approval request is observed in controllerd's log, then the blocked invoke is allowed through the host input socket and its compositor route, decision, and key are verified in provenance. The corrected run passes all 27 checks. A separate read-only capture at `/tmp/aurora-controls-live-check.png` showed the app, click counter/button, domain badge, and Deskbar row. These checks establish mapping/rendering and approval routing; pointer interaction with the Controls window and the remaining desktop acceptance checklist remain open.

The 2026-11-11 `/tmp/atlas-menu-refresh-final` run is an earlier 113-frame capture from before registry discovery became lazy; it verifies the isolated video seek and successful ImageMagick `identify@v1` invocation. The earlier 109-frame run at `/tmp/atlas-menu-lazy-lookup` uses the lazy-start path and shows the ready **10 actions** row plus successful `identify@v1` under the declared Pictures grant. The verified delayed-lookup run at `/tmp/atlas-menu-transition-final` shows **Finding actions…** at frame 76, the same row refreshed to **10 actions** at frame 77, the populated provider verb list, and `completed identify@v1 (org.aurora.magick)`. The same-menu transition is now captured. Live invocation with user files remains an acceptance item.

**Live review runtime checks (2026-11-11).** The first nested run showed a black host capture and stalled Wayland clients. The winit source is now polled from a 16 ms calloop timer. Client and host redraw causes are coalesced; empty Wayland dispatches no longer request continuous frames. A capture request renders from the shared offscreen target without swapping the host window, so a hidden or occluded host window cannot block the capture response. The main calloop loop sleeps on real sources instead of adding a duplicate 60 Hz timeout. On a fresh `harness/atlas-demo --live` run, `wayland-info` returned 1,961 bytes of globals, controllerd launched Atlas in its isolated `win-atlas-…` domain, and the compositor logged the attested client connection. `aurora-capture` then wrote a 1856×1160 PNG successfully.

**Live capture refresh (2026-11-12).** A read-only capture at `/tmp/aurora-current-goal-review.png` showed the running Atlas window, its per-window domain badge, Deskbar, and dock. It exposed the right-side Deskbar overlapping the rightmost portion of Atlas's Modified column. The compositor now reserves the Deskbar's vertical side strip in the work area used for new, maximized, recovered, constrained, and restored windows; restored windows keep their saved size when it fits and request a safe fit to the new work area when it does not, before their position is clamped. Chrome continues to place itself against the dock-only area. The compositor release build and `git diff --check` pass. This capture predates the change, so live overlap review after a fresh compositor launch remains open. The running demo was left untouched because it still had an active host drag client.

The live capture at `/tmp/aurora-live-review-clean.png` was visually inspected: it shows the mapped Atlas frame, isolated-window badge, Deskbar app row, and desktop composition. This closes the nested rendering/capture blocker and provides a live visual review surface. Hands-on interaction acceptance is still open for the checklist below; the capture alone does not verify switcher controls, video seeking, host-file drop approval/release, Masonry density, thumbnail/cache reuse, live rubber-band selection, live drag/drop, or motion settings. Scripted reorder and second-launch restoration are covered by the headless Atlas walkthrough.

The headless Atlas walkthrough computes its PNG and README row positions from the number of
fixture directories, so an ffmpeg-generated `Videos` folder cannot shift those scripted targets. When FFmpeg is available, it creates a valid 96×72 PNG under the fixture `Pictures` directory. The latest 105-frame delayed run opens **More actions…**, captures the pending row and its in-place ready refresh, opens registry image verbs, invokes ImageMagick `identify@v1`, and captures the successful Atlas result.
Quick Look's full-window band had been assigned a fixed zero height; it now takes the available
height, so its preview and timeline render. The latest `/tmp/atlas-action-invocation-3/atlas.mp4` is
a 107-frame capture; its Quick Look frames show the isolated midpoint at 0:02 / 0:04, the scrubber
at 0:03 / 0:04, and the decoded selected frame. The headless Atlas client runs directly in its
fixture home while preview decoder verbs run through controllerd's isolated domain runner.
Seeking with personal media in the live Atlas window remains open for acceptance.

For the live review on 2026-11-11, the `kits/build/ui/atlas` binary was launched through the
running controller in a new isolated window; its staged executable matches the built target
byte-for-byte. A changing four-second MP4 is seeded in the window's private `~/Pictures` and
`~/Videos` folders for Masonry and Quick Look review, and a separate copy is mounted read-only at
`/run/aurora/drops/1/review.mp4` for the host-drop flow. In the latest rebuilt run, the compositor
served registry globals, mapped Atlas under its attested window identity, and produced the
visually inspected `/tmp/aurora-atlas-review-current.png` capture (1856×1160). It shows the Atlas
window, domain badge, sidebar, and Deskbar. Live video seeking and the
host-drop directory-approval/preview/release sequence still require hands-on review.

**Host file-drop integration refresh (2026-11-12).** `harness/atlas-drop-review` builds and
launches the exact `atlas` executable named by `apps/atlas/manifest.toml`, bridges a host file
through the compositor's host DnD path, verifies the controller grants the launched Atlas window
read-only access, and captures Atlas browsing the temporary mount at
`harness/atlas-drop-review-out/granted-drop.png`. The regular-file grant follows decision 0020's
explicit-drop path and does not raise a second prompt; the capture shows the file and its temporary
read-only notice. This verifies transport, domain attribution, controller grant, mount visibility,
and Atlas navigation in an isolated composed review. It does not replace live review of directory
approval or media preview. The harness also opens Atlas's file context menu, invokes **Release access
to this drop**, waits for controllerd's successful unmount record, and captures the return to private
Home at `harness/atlas-drop-review-out/revoked-drop.png`; this verifies the file revoke action in
the composed flow.

**Dropped-media preview UI integration (2026-11-12).** The composed `harness/atlas-drop-review`
flow now includes a generated host PNG inside the approved directory. Atlas opens the mount,
shows the child file, opens the Preview pane, requests the isolated `thumbnail@v1` decoder, and
renders the returned 96×72 thumbnail after a second trusted approval. The first run exposed a
controller predicate that rejected every decoder with a declared structured `Output` schema.
That field describes the verb's JSON result (including RGBA bytes); it is not a filesystem output
path. `PreviewDropped` now requires the decoder to be isolated and read-only, while `Invoke` and
`checkPaths` still forbid a filesystem output path for read verbs. The same flow then passed and
released the directory. Captures: `directory-contents.png`, `directory-preview-pending.png`,
`directory-preview.png`, and `directory-revoked.png` under
`harness/atlas-drop-review-out/`. The trusted prompt overlay is intentionally omitted from ordinary
screen captures; controller/compositor logs record the specific `thumbnail@v1` prompt and explicit
allow. Live review remains necessary for the visual prompt and hands-on interaction.

The 2026-11-11 refresh completed `cmake --build kits/build -j4`, `cargo build --release` in
`compositor/`, and `go build ./cmd/controllerd` in `controller/`. The Atlas target was already
current; the nested review capture was refreshed after the build. These are build and rendering
checks only; they do not count as live interaction acceptance.

**Domain attestation status.** Controller bus registration now enables namespace attestation, and `domain run` registers each sandbox run's live namespace IDs before releasing the app; busd removes that run when it exits. controllerd passes its configured session socket into both command and window launches, including when `--socket` differs from the parent environment. Tests verify the registration flag, socket propagation, and the full domain-run → strict-attestation busd → `bus.inspect@v1` live PID → run cleanup flow. The refreshed headless and live walkthroughs confirm Atlas launches through controllerd with an attested `win-atlas-…` identity and declared grants. The recorded interactive review used a fresh controller/compositor and the walkthrough's private temporary bus socket.

**Current implementation note.** The Atlas target builds with `cmake --build kits/build --target atlas`.
It now defaults to its full in-window toolbar, updates the Wayland title as folders change, keeps
Places bookmarks per user, shows Trash and mounted volumes, reads bounded text previews from
identity-checked regular files without following symlinks or opening special files, and invokes
default or selected `registry.plumb@v1` actions through
`registry.invoke@v1`. The sidebar and preview respond to the specified narrow-window bands, and
the filter collapses to a toolbar icon. Isolated thumbnail replies are converted off-thread and
published through the UI queue only for the still-selected item; selection changes request previews
only while the Preview pane is open, and Space requests Quick Look on demand. Those implementation facts do not mark a stage complete;
the stage checks remain the acceptance criteria.

**Atlas view-state read bound (2026-11-12).** Per-folder view persistence now opens configuration
files without following symlinks, verifies a regular file, and enforces the 1 MiB ceiling during
the read rather than after unbounded stream allocation. The cross-window merge leaves the existing
state file untouched when it cannot be read safely, avoiding loss of other folders' saved state.
Places bookmarks now use the same bounded, no-follow read; they are written as a JSON string array
so valid paths containing newlines round-trip, while existing line-based files migrate on the next
successful save. Oversized, malformed, symlinked, or invalid shared bookmark state is preserved
instead of being treated as empty. Add/remove now report persistence failures in Atlas's status line
while keeping the current session's tree responsive.
`cmake --build kits/build --target atlas -j4` and `git diff --check` pass. Live multi-window
state-merge review remains part of Atlas acceptance.

Recent daily-driver correctness work makes keyboard and context-menu file operations resolve the
active view's actual selection (and no-op when it is empty), rejects a regular-file copy if the
source changes during transfer, and settles fallback directory-watch snapshots only after a
detected change. Recursive Trash removal is anchored to no-follow directory descriptors, and
recursive copy walks source and destination through no-follow directory descriptors, rejects
destinations inside the source tree, and skips its own staging root if a concurrent rename changes
that relationship. Failed and cancelled directory copies now attempt to recursively remove the
incomplete staging tree, independent of the operation cancellation token; cleanup remains scoped
to the destination tree Atlas created. The Places tree exposes an optional per-row drop-target
predicate; Atlas highlights only directory destinations and the intentional Places “Add folder”
target, and revalidates eligibility on release. Section headings and disabled rows no longer look
like valid move destinations. The full `cmake --build kits/build -j4` passes. Drag
ghosts use the directory kind already held by the visible row model, so starting a drag does not
stat a path on the UI thread. These paths are build-checked; filesystem-race behavior,
multi-selection interaction, and live external delete/atomic-save behavior still need hands-on
acceptance.

The Filesystem tree in Places now retains the alphabetically first 2,000 folders rather than the
first 2,000 returned by `readdir()`. It scans on its worker, keeps a bounded candidate set, and adds
a disabled row explaining that the main file list can browse the rest. The shared Atlas/chooser
build succeeds; visual review of the large-directory row remains open. Places also invalidates
cached and queued tree reads when the mounted-volume snapshot changes. Each read carries a cache
epoch, so an in-flight read from a removed/replaced mount cannot republish stale children at the
same path. Inaccessible directories now show their `opendir` error rather than appearing empty;
mid-enumeration failures keep the visible partial rows and append an explanation. The full
`make build` passes. Per-folder invalidation now also removes queued work and advances a request
ticket, so a read already in progress cannot refill stale children after a move or rename; global
invalidations (including bookmark edits) advance the cache epoch. Live mount/unmount, permission-
error, and move/rename race review remain open.

The latest Atlas pass adds a named Masonry mode over the existing deterministic shortest-column
gallery layout. It adds per-folder density and Name/Type/Size/Modified sorting, identity-aware
motion reflow, per-column visible-row indexing, and drag/drop. Atlas also remembers each visited
folder's view, selection, scroll position, sort column and direction, and manual card order in a
bounded per-user settings file, including the active folder on normal shutdown. Resized
list-column separators are stored
per folder as responsive width adjustments immediately after a resize gesture, with a reset action
in the presentation menu. The 256
most recently used folders are retained, saved identity lists are capped, and old records are
evicted before the JSON approaches
the 1 MiB load limit. It restores state through
Back/Forward and across launches, and uses fractional pixel offsets for list and icon-grid scrolling. Dragging near an
edge scrolls the list and Places tree while the pointer stays still; a short hover opens directories
in either destination view. File and directory copy/paste run on a worker, stage copies before publishing
them at the destination, preserve permission bits and access/modification timestamps, sync copied
file data and directory contents before publishing, show byte progress, and accept Escape cancellation.
Cross-filesystem cuts sync the destination parent before removing the source and sync the source parent
after cleanup; interrupted source cleanup preserves
the complete destination copy. Trash percent-encodes original paths in `.trashinfo`, writes and
syncs each record to a private temporary file before atomically publishing it and moving the
source, skips orphaned record names, caps record reads, restores without overwriting, and uses
staged cross-filesystem copies on a worker. Both successful same-filesystem and cross-filesystem
restore paths remove the `.trashinfo` record after moving the item back. Restore reads metadata and operates on Trash, destination,
and staging entries through opened directory descriptors; the no-overwrite move remains atomic if
the destination changes after inspection. Trash moves use the mounted volume's `.Trash/$uid` or
`.Trash-$uid` when available, with per-volume Trash entries in Places; records use volume-relative
paths, and restore confines them to that volume after verifying the opened destination directory.
Trash moves
and restores show copied byte counts and accept Escape cancellation, including during cleanup. If
cancellation arrives after a cross-filesystem copy is published, Atlas retains the complete copy
and its recovery metadata alongside the original/Trash item; it does not try to roll back with a
second recursive delete. The completion message says when both copies may remain.
The per-user XDG Trash fallback now creates nested `XDG_DATA_HOME` paths recursively and opens
`Trash`, `Trash/files`, and `Trash/info` without following their final symlinks. It requires those
directories to belong to the current user and makes them private before using them; an unsafe or
unavailable fallback now refuses the operation with a status message. Before a move, Atlas opens
the selected source parent and Trash `files` and `info` directories without following final
symlinks, validates Trash ownership and private mode, and creates, publishes, syncs, and cleans up
the `.trashinfo` record through the pinned `info` descriptor. Same-filesystem moves use no-overwrite
`renameat2` between the pinned parents; cross-filesystem staging, publication, cleanup, and source
removal use the recursive descriptor helpers. Atlas syncs the destination directory after
publication and before deleting a cross-filesystem source, then syncs the source directory after
cleanup, including partial or cancelled cleanup; a destination sync failure retains the original.
Partial-operation status now reports the completed work and its remaining error without calling the
operation refused. `test_trash_dirs` covers
nested creation, private ownership/modes, and refusal of Trash root/files symlinks; it passes with
the Atlas target build. Live delete/restore review remains open.
Masonry requests thumbnails only for visible media under
`~/Pictures` and `~/Videos`: isolated raster thumbnails for images and representative midpoint
frames for videos, with two requests in flight and a bounded 48-entry memory cache keyed by path and
file version (device, inode, size, and nanosecond mtime/ctime); it keeps placeholder card sizes
until a preview arrives. A changed file at the same path cannot reuse old pixels, and a late decode
is discarded when its file version no longer matches. Visible Masonry requests now include image thumbnails from
`~/Pictures` and representative video frames from `~/Videos`, with separate cache namespaces and isolated decoders. A manual live review against `~/Pictures` confirmed that visible Masonry
cards receive isolated PNG thumbnails and selecting one displays its isolated Quick Look image.
Video cards now request a representative frame near the clip midpoint through the isolated FFmpeg
service; live visual review of those cards and their cache reuse remains open.
`ThumbnailNode` reserves a stable preview frame while decoding is pending, so the async reply can
invalidate pixels without requiring a layout change. Full acceptance screenshots and interaction
review remain before stages are called complete.

Incoming host file and folder drops now use the controller's window-scoped, read-only powerbox
mounts as browse locations. Atlas routes those mount paths into the directory reader instead of
treating them as files to move, and it does not persist temporary mounts as Places bookmarks.
Dropped media now uses a controller-mediated preview route: Atlas submits only its guest drop path,
the controller resolves it against that live window's drop record, asks for exact-file decoder
approval once per decoder while the drop remains live, and mints a fresh single-use read ticket for
each isolated decode. Host paths and grant records are not returned to Atlas. Hands-on approval,
deny, browse, and drop-release review remain outstanding. The live `harness/atlas-demo --live`
recipe now gives its compositor and controller a private per-session drop socket, so host-file drop
review does not collide with the desktop session; drag a host file onto Atlas and browse its live
mount under `/run/aurora/drops/`.

List, icon-grid, Masonry, sidebar-tree and breadcrumb labels now render Unicode bidi controls and
C0/C1 filename controls as visible `<U+....>` escapes. The underlying row values and filesystem
paths remain unchanged, so a spoofed display name cannot mislead the operator or break open,
rename and transfer actions.

Atlas's directory reader watches the active directory off the UI thread. Entries reported as
`DT_UNKNOWN` are classified during that detached scan, so network and synthetic filesystems still
show directories with correct icons and ordering. Spring-opening a directory during drag uses that
classification instead of probing the mount synchronously on the UI thread. On Linux, inotify listens
for entry changes and installs direct watches for existing children so file writes and attribute
changes trigger refreshes too. If inotify or any child watch is unavailable, the worker keeps a
75 ms directory-signature poll and fingerprints child metadata every 500 ms for folders under
256 entries, or every 2 seconds for larger folders. Both paths check cancellation during filesystem
walks; the quiet-period settle still compares child fingerprints so in-place edits are not missed.
Watches are installed before the initial
scan, and navigation or shutdown wakes the worker immediately. A detected change triggers an
off-thread rescan; the UI preserves identity-based selection and reports removed rows in the status
bar. Replaced entries restart visible-row metadata reads, and thumbnail lookup checks file version
before reuse, so in-place edits invalidate stale size/date and thumbnail data. An open Quick Look
also reloads the same selected identity after a watcher refresh, cancelling its previous request so
edited text and media do not remain stale. Extending a live filter now narrows the existing match
index instead of rescanning the whole directory for each keystroke; clearing or broadening it still
rebuilds from the full entry list. The Devices watcher compares mount source, filesystem
type, and mounted root device/inode as well as path and label, so swapping a volume at the same
mountpoint refreshes local Trash discovery. Device and mount-local Trash probes run in that worker;
opening the Places root never stats remote bookmarks or mounted volumes on the UI thread. Inotify
bursts now settle for 90 ms (bounded at 180 ms) before publishing a refreshed snapshot, preventing
common atomic-save rename sequences from briefly appearing as external deletions; navigation
cancels this wait. A Linux inotify check now measures delete-to-published-snapshot time and
simulates an atomic-save rename; it passed ten consecutive runs, with each deletion under the
design's 200 ms C8.6 threshold and no intermediate temp or missing-file snapshot. The non-inotify
fallback still polls child metadata every 250 ms and is not covered by that latency claim. Live
external-delete/atomic-save review on other filesystems and the remaining hands-on interaction
acceptance are still pending. The Atlas target build passes after reducing fallback fingerprint
frequency; the adaptive timing has not yet been measured on remote filesystems.

`AURORA_UI_SCHEME=light` selects the design's light client palette, including procedural icons;
the compositor shell chrome and dock continue to use their own theme.

The media providers use the isolated ImageMagick app for `thumbnail@v1`,
`pdf.thumbnail@v1`, and `icon.rasterise@v1`, and the isolated FFmpeg app for `frame.thumbnail@v1`.
Raster, PDF, and video input are limited to 64 MiB and 256×256 RGBA; icon PNG input is
limited to 2 MiB and 128×128 RGBA output bounds. Atlas requests PNG theme icons only for demanded
rows, cancels requests that scroll out of view, and keeps bounded 256-entry RAM and disk caches
keyed by source identity and device-pixel size. Disk cache entries are raw bounded RGBA data, written
atomically beneath the user's cache directory and ignored if malformed or not user-owned. Preview
cache-key metadata reads and cache hits run on provider workers, so filesystem `stat` calls cannot
stall the Atlas window loop. SVG theme
entries use the toolkit's restricted parser rather than an external delegate. Quick Look and visible
Masonry previews use the same asynchronous provider; Masonry runs two decodes concurrently and
keeps 48 in-memory thumbnails per folder. The controller refuses host fallback when isolation is
unavailable. PDF previews use Poppler inside the isolated domain with input, time, memory,
output-file, pixel, and RGBA limits; ImageMagick policy continues to deny delegates. Video previews
use the FFmpeg app's file-only protocol, input cap, memory, CPU, wall-time, thread, output-size, and
RGBA limits. The isolated frame verb returns clip duration, defaults to the midpoint (`duration / 2`),
and accepts a selected timestamp; Atlas exposes that selection through a scrubber and an explicit
Preview frame button. Video extraction and timestamp-selection plumbing are implemented and
build-checked. Dropped media requests now use the live drop table and exact-file isolated decoder
approval; the isolated FFmpeg demo verifies midpoint defaulting and a distinct selected-time frame.
Real-user-clip seek review plus hands-on approval, browse, and release review remain open.
The compositor has disabled-by-default Atlas effect policy, a bounded-region protocol, and owner
validation in [atlas-panel-effects.md](docs/atlas-panel-effects.md). Atlas submits panel bounds and
aggregate selection/media hints; when policy is enabled and motion is not Off, its active list,
icon, or Masonry content background uses per-pixel alpha. `Fx::render_scene` now consumes the
bounded state and draws a clipped selection-centered bloom behind that panel, using media density
and the palette seed for subtle variation while reusing the existing glass backdrop. Motion Off,
desktop-hidden, and fullscreen-covered states skip the panel shader pass. The Presentation menu's
translucent sidebar remains a separate client-side option. Fully covered panels skip the effect
draw using later Wayland surfaces' declared opaque regions (and conservative X11 window bounds);
partial overlap continues to render. With window glass disabled, a separate scene snapshot keeps
the panel effect available without a render-target feedback loop. The Effects settings page now
exposes enable, strength, and region size; hands-on visual review remains open.
The shell now joins controller-stamped surface publishers to kernel-attributed Wayland client
domains before drawing published action chrome, preventing another client from borrowing those
actions with a copied app id/title. Final visual acceptance still needs light/dark, large-directory,
drag/drop, and reduced manual Masonry reorder, and reduced motion review on the live compositor.

**Live terminal launch refresh (2026-11-12).** The release compositor was rebuilt and opened with Atlas running in its own attested window domain. Aurora Terminal was then launched through `registry.launch@v1` as `win-terminal-5755564a-475ce6`; controllerd reports its isolated identity and Wayland grant. A direct compositor capture at `/tmp/aurora-review-settled-final.png` shows the terminal mapped above Atlas with one `sh-5.3$` prompt. The sandbox read-only mounts the user's conventional font directory, and the terminal's current font selection prefers Hack Nerd Font Mono, then Hack, before the system fixed font. This confirms launch and initial rendering only; typing, cursor behavior, selected-font appearance, resize, scrollback, and clipboard still need hands-on review.

**Terminal Tab input (2026-11-13).** The shared widget focus handler previously consumed Tab for focus traversal before a terminal could send it to the shell. Focusable widgets can now opt into literal Tab input, and Aurora Terminal does so; Atlas list/icon/Masonry panes retain their contextual Tab selection and focus handoff. `aurora-terminal` and `atlas` targets both rebuild successfully. Shell completion still needs live keyboard review.

The rebuilt terminal is now running in the review compositor as isolated window `win-terminal-5755564a-17d707`, launched through `registry.launch@v1` with its declared Wayland grant. The controller confirms the launch survived startup; no native input surface is available here to exercise shell completion.

**Terminal shell selection refresh (2026-11-12).** The domain launcher now passes the host's selected
`SHELL` only to `org.aurora.terminal`, and only when the resolved executable is under the sandbox's
read-only `/usr` mount. A fresh `make build` passed; launching a second Terminal through
`registry.launch@v1` created isolated domain `win-terminal-5755564a-52a260`, whose child process is
`/usr/bin/fish`. The compositor capture at `/tmp/aurora-terminal-shell-review.png` shows Fish's
welcome text and prompt. The previous `/bin/sh` terminal remains open. This verifies shell selection
and initial rendering; typing, cursor behavior, selected-font appearance, resize, scrollback, and
clipboard still need live review.

### Applications in Aurora

The nested compositor now runs as an interactive KDE window when started without `--headless`.
`harness/aurora-up` starts busd, controllerd, and the release compositor together; the compositor
creates its nested Wayland socket and accepts clients such as Atlas. The guest event loop is
redraw-driven by the host compositor so it does not stall on competing frame submissions. The
Deskbar header opens a categorized Applications menu for registry-backed windowed apps, and
`Super+Space` opens the full Aurora app catalog for file-action tools.
Tall Applications menus scroll under the pointer wheel, with a configurable rapid-wheel-burst
acceleration enabled by default; holding the pointer near the viewport's top or bottom edge now
continues scrolling at a proximity-based rate until the pointer leaves the edge zone or the menu
reaches its end.
The built-in dock keeps Window Switcher available while the app registry loads and shows a concise
loading, unavailable, or empty-catalog status beside it. Once the registry responds, the status
clears and the launchable window apps populate with the existing staggered arrival. A fresh release
compositor capture shows the loading state followed by the settled app list; live launch and pointer
acceptance remains open.
The same review session also launched Haiku Browser through the controller as
`win-browser-065de6a8-52736b`, with its declared Wayland and `example.com` grants. The capture at
`/tmp/aurora-network-demo.png` shows its **Network demo** button inside Aurora. The demo's allowed
`example.com` request, refused `example.org` request, and resulting Deskbar host rows still require
the operator to activate the button and review the live events.

The menu also has a separate, scrollable **Host applications** section populated from freedesktop
`.desktop` entries under the user's XDG application directories. It honors desktop visibility and
override rules, resolves `TryExec`, and launches parsed `Exec` arguments directly without a shell.
Children are directed to Aurora's nested Wayland socket, advertise a Wayland session, and receive
Aurora's XWayland `DISPLAY` when enabled; the outer desktop's `DISPLAY` is removed otherwise,
along with inherited GTK/Qt/SDL/EGL backend overrides that could force X11 when no nested
XWayland server is available. This lets those toolkits select Aurora's Wayland session instead of
failing or opening into KDE.
A fresh `make build` completed after this routing change; host-app placement still needs live
acceptance in the nested desktop.
It also honors an existing absolute desktop-entry `Path` as the app's working directory; discovery
canonicalizes it off the compositor thread before launch.
These applications run as ordinary host session processes, outside Aurora app domains; the menu
labels that boundary explicitly. The freedesktop discovery path is distribution-neutral. Catalog
scanning now starts on a background worker during shell initialization, so opening the menu never
walks and stats the host's application directories on the compositor thread. If the catalog is
still loading on first open, the menu shows a loading row and refreshes itself when scanning
finishes. Selecting a host app schedules both process creation and child reaping on a named,
fallibly-created worker, keeping command startup off the compositor event thread and avoiding a
panic if the OS cannot create the worker. Desktop-entry working directories and `Terminal=true`
requests are honored; terminal requests use the configured Aurora terminal and its `-e`/`--`
command handoff. The Applications menu can rescan the host catalog after software is installed or
desktop entries change, and can retry when a scan fails to start; scans are coalesced and remain
off the compositor thread.
Runtime review across KDE categories, long menus, and common application command forms remains.

**Terminal status:** a first-party `aurora-terminal` UI, bundled libvterm parser/emulator, and PTY
session are registered as a windowed app. The app launcher starts it in its own domain with a
Wayland grant; its shell inherits that domain's private home and capability set. It prefers Hack
Nerd Font Mono and falls back to Hack or the system fixed font. The PTY sets `TERM=xterm-256color`
and `COLORTERM=truecolor`, matching the emulator's screen, key, and color handling. Bounded
scrollback now retains up to 2,000 lines; mouse-wheel input and Shift+PageUp/PageDown move through
history, and the live cursor hides while reviewing older output. Dragging selects terminal cells;
Ctrl+Shift+C copies selected text and Ctrl+Shift+V pastes through the toolkit clipboard into the
PTY. Haiku `BClipboard` also bridges the system `text/plain` selection through Wayland, using the
keyboard input serial for keyboard copy. Its `StartWatching` and `StopWatching` methods now deliver
`B_CLIPBOARD_CHANGED` on local commits and Wayland system-selection changes, dispatching messages
off the presenter event thread. The Haiku compatibility target builds; live watcher behavior still
needs interaction review. Paste honors DECSET 2004 bracketed-paste mode: libvterm
reports enable,
disable, and reset changes, and clipboard text is framed only while the child application requests
it. PTY writes now queue partial nonblocking writes and drain them when writable;
the queue is bounded at 1 MiB and a paste that exceeds the limit or available queue capacity shows
a visible status message. The integrated `make build` succeeds with these changes. The terminal was
relaunched previously in its isolated window domain and a capture showed its shell prompt. Closing
the terminal now stops the PTY process group, so a foreground editor or pager does not survive as
an orphan after its shell window closes. A read-only inspection of both currently running terminal
domains confirms `/usr/bin/nano` and
`/usr/share/terminfo` are visible through the sandbox's `/usr` mount, so the chosen nano MVP path
is present in the launch environment. The `org.aurora.nano` manifest now starts the fixed
`/usr/bin/nano notes.txt` command through Aurora Terminal, and changes to that launch command
require fresh manifest consent. Manifest validation and controller compilation pass; launching
Nano interactively and verifying its keyboard, resize, and save behavior remain live acceptance.
Remaining work is interactive acceptance of typing, selection/clipboard (including bracketed paste
with an application that enables it), resize, scrollback, exit,
font rendering, and the isolated shell's intended filesystem and command availability. `libghostty`
remains an optional future backend; the MVP no longer depends on an installed host terminal.
The current full build compiles `test_terminal_vterm` against the four-style-font render API;
`cmake --build kits/build -j4` and the top-level `make build` both complete successfully.
Haiku compatibility now also implements `BApplication::SetPulseRate` through the bundled
`BMessageRunner` and in-process registrar timer, delivering `B_PULSE` through the app looper at
Haiku's 100 ms rate granularity. `RegisterLooper` and `UnregisterLooper` now track non-window
loopers and request their shutdown when the application is destroyed. `GetAppInfo` now reports the
current process's team, app looper thread/port, launch flag, and signature; it cannot provide an
executable reference or resolve other teams without a registrar. The Haiku compatibility target
rebuilds; live pulse, app-info, and auxiliary-looper lifecycle behavior still need interaction
review.

### Network visibility and operator profiles

**Permissive proxy, telemetry, app profiles, and Deskbar controls are implemented; live acceptance remains open.**
Every sandboxed domain uses the host-side proxy, and the compositor Deskbar consumes `net.conn` /
`net.summary` events to show observed hosts, verdicts, and counts by domain. With no explicit host
grants, requests are permitted through the proxy and reported; explicit host grants continue to
restrict the domain to those exact names. An operator can now create a persistent, app-scoped block
profile with `domain net-profile <domain> block <observed-host>`, list it, unblock entries, or clear
it. The policy is stored outside the app-writable config mount and the host proxy reloads it for
each new connection, so changes apply to all windows of that app without restarting them. In the
Deskbar, right-click an observed host and choose **Block for this app** or **Unblock for this app**;
the helper runs off the compositor thread and the row/status update on completion. Failure to create
that worker now logs the cause and returns a visible failed-action notice instead of silently
dropping the request. Live compositor review of those actions remains open.

**Completed in the current implementation:** egress goes through the observable host proxy by
default, while the domain retains an empty network namespace that blocks raw sockets and direct
DNS. Explicit host grants select strict allowlist mode. Optional per-app deny profiles are stored
and reloaded by the proxy on each new connection. Deskbar host rows now offer app-wide block and
unblock actions. Established CONNECT tunnels are rechecked against the live policy every 250 ms;
newly blocked or otherwise disallowed tunnels are closed, and a policy-load failure closes them
fail-closed. A focused `TestProxyRevokesEstablishedConnectTunnelWhenAppProfileBlocksHost` proves
that a live CONNECT socket closes after an app-profile block and records the revocation in the
connection report; `go test ./internal/dom` passes. Runtime acceptance through Deskbar against a
real sandboxed network client and live visual review remain open. Linux trust-store discovery is
behind an injectable `CABundleProvider`; one resolved bundle
is mounted at a stable guest path and supplied through the conventional environment variables for
Go/OpenSSL/curl, Python requests, Git, and Node. The adapter checks
common distro layouts and accepts `AURORA_HOST_CA_BUNDLE` for custom layouts. If no usable bundle
is found, `domain run` warns that TLS verification may fail and names the override. Cross-distro
runtime validation remains open.

### Performance

Measured, not guessed. See [`docs/performance-architecture.md`](docs/performance-architecture.md).

- **Done:** a frame was waiting on the GPU 28 times and needed to wait once. 24 ms to 3.6 ms at
  1856x1160, no visual change. A drag cost 43 full window reallocations and now costs 2.
- **Done:** clips did not nest in the toolkit, so damage tracking bought nothing and a frame
  with 9% of its area damaged did the work of a full one. Atlas went from 10.9 ms a frame with
  81 of 82 frames over the 8 ms budget, to 2.3 ms with 3 of 82 over. It also fixed a reported
  sidebar "loop": the state was only ever toggling once, and the stale pixels of a discarded
  damage clip were showing the panel open and closed at the same time.
- **Done:** the shader wallpaper clock follows Full/Reduced/Off motion policy and pauses while a
  fullscreen surface occludes the desktop, resuming without a time jump. The nested winit backend
  pumps host events at 16 ms independently of rendering. A compositor-owned dirty signal schedules
  redraws after client dispatch, host input, resize, capture, trusted and Deskbar changes; timed
  redraws continue only for active shell, effects, Deskbar and window-decoration transitions. The
  wallpaper pauses while fullscreen content covers it. Static idle scenes no longer redraw on each
  host pump. Window-decoration focus and close-hover easing now participates in this scheduler, and
  Motion Off settles those transitions immediately. Runtime idle-frame and transition review remains.
- **Fullscreen wallpaper coverage (2026-11-12):** the suspension check now requires a mapped
  fullscreen window whose client surface tree declares opaque regions covering the complete output.
  A transparent fullscreen client therefore keeps the animated wallpaper visible and advancing;
  shader time and video playback pause only behind actual opaque coverage. Initial fullscreen
  commits now skip the regular work-area fit, which had been shrinking them after the fullscreen
  configure. `demos/wallpaper-occlusion/run.sh` captures the transparent and opaque cases on a
  separate headless compositor. The latest run passed both assertions: transparent fullscreen advanced the shader clock by 4 red-channel levels, while opaque fullscreen paused it (10-level capture delta). Live review of user-video pause/resume and the transition remains open.
- **After:** the Haiku app_server onto the pooled damage path, where one present measured
  4.5-5.9 ms against 0.19 ms warm.

### Userland utilities

All five are now verbs with a declared effect class and caller rule (decision 0024,
`system.verbs@v1` lists them). Four of the five are READ ONLY, and each says why.

- **Sound** is the complete one: `system.audio@v1`, `.set@v1`, `.mute@v1` and `.sinks@v1`, run end
  to end against real PipeWire over a real bus.
- **Display** is `system.display@v1`: connectors, their mode lists, and the EDID's preferred mode,
  millimetre size and the scale `drm.rs` would derive from it. The mode actually SET, the scale in
  force and "which is primary" are the compositor's and are reported as unavailable with the
  reason. No write verb: the compositor owns scale.
- **Pointer** and **keyboard** are `system.pointer@v1` and `system.keyboard@v1`, reading the
  theme's `[input]` table. No write verb, and not for lack of time: the theme file has one writer,
  the compositor, and a second one in Go is the theme-drift defect by construction. Those values
  also reach libinput only on the DRM backend, which has never run on a display.
- **Networking** is `system.network@v1`, read only by decision: changing network configuration is
  a different risk class and 0015 already owns what a network grant means.
- The agent gateway can now expose read-only system queries through an exact `system_verbs` policy
  allowlist. Results are audited as `agent.tool.call` / `agent.tool.result`; the controller still
  enforces its session-only caller rule. Writes and destructive system verbs remain unavailable to
  agents. Agent-owned domains and capability-handle-derived policies are still future work.

---

**Fresh scripted file-copy verification (2026-11-12).** `harness/atlas-demo` now drives Ctrl+C/Ctrl+V in the headless compositor, verifies the published `README copy.md` byte-for-byte against its source, and captures the completed copy in frame 98. The full 147-frame walkthrough completed with its video seek, publisher-routed preview-frame, and `identify@v1` steps. This also corrected the walkthrough's README row calculation, which had clicked the blank row and therefore had not actually tested the selection or copy operation. The run verifies same-filesystem staged file copy and publication; live user interaction, cross-filesystem move, and Trash restore review remain open.

**Fresh scripted Trash verification (2026-11-12).** The 171-frame `harness/atlas-demo` run copied `README.md`, deleted the copy to recoverable Trash, opened the Trash context menu, selected **Restore**, and verified the recovered file byte-for-byte. The run caught and fixed two defects: Trash directory classification parsed the parent component incorrectly, and a deferred menu validator captured the directory path by reference. Unit checks now cover XDG, mount-local and shared Trash paths plus nearby non-Trash paths. This confirms same-filesystem Trash/restore behavior; cross-filesystem and live pointer review remain open.

**Fresh integrated Atlas walkthrough (2026-11-12).** Against the rebuilt `build/bin` artifacts, `ATLAS_DEMO_OUT=/tmp/atlas-goal-review-last harness/atlas-demo` completed all 171 frames. It selected and decoded a later video timestamp in both preview surfaces, invoked the controller-routed `preview-frame` action at 1.25 seconds, byte-checked staged copy and Trash restore, and ran `identify@v1` on the selected fixture PNG. The resulting MP4/GIF are in `/tmp/atlas-goal-review-last/`; scripted success does not replace the live review gates in Stages 2–11.

**Fresh Atlas host-drop security walkthroughs (2026-11-12).** After `make build`, `ATLAS_DROP_REVIEW_OUT=/tmp/atlas-drop-review-goal harness/atlas-drop-review` passed the host-file copy grant/revoke flow, the stronger directory approval, browsing its contents, separate decoder approval for the dropped PNG, and directory release. `harness/atlas-drop-preview` then passed both allowed and denied timestamped video previews through controller-owned drops; both result paths hid the host path and both drops released. The first walkthrough's captures are in `/tmp/atlas-drop-review-goal/`. These headless checks cover routing and policy outcomes; pointer approval timing and visual acceptance on the user's desktop remain open.

**Thumbnail cache hardening (2026-11-12).** Atlas now walks cache-directory components from a pinned root with `openat(O_NOFOLLOW)`, refusing symlink components and `..`; cache reads, temporary writes, atomic publication, timestamp updates, directory enumeration, and eviction stay anchored to the opened leaf descriptor. The leaf remains current-user-owned and mode 0700, while cache entries remain bounded and no-follow. A process-local writer lock keeps thumbnail publication and eviction scans from racing above the configured entry cap. `cmake --build kits/build --target atlas -j4`, the full `make build`, and `git diff --check` pass. The refreshed `test_media_cache` run passes all 14 checks, including symlinked-parent refusal and concurrent writers preserving the configured entry cap, alongside reuse, invalidation, corruption, and eviction bounds. Live visual thumbnail reuse remains in the Stage 10 review queue.

**Dropped-directory release cleanup (2026-11-12).** Releasing a controller-approved host directory now invalidates the asynchronous Places tree cache before returning Atlas home, so revoked host children disappear immediately. Folder navigation also refreshes or clears Quick Look for the new selection, preventing a preview of a released host file from lingering after access ends. The rebuilt Atlas passed `ATLAS_DROP_REVIEW_OUT=/tmp/atlas-drop-review-after-preview-clear harness/atlas-drop-review`; the `directory-revoked.png` capture confirms the dropped `host-folder` row and the old image preview are both absent. `git diff --check` passed.

**Applications menu collapse safety (2026-11-12).** Collapsing a category now clears keyboard selection if it points to an action hidden by that collapse, so Return cannot invoke an invisible app. All 5 `shell::menu::tests` pass. The Rust build reports existing unrelated warnings in `tests/chrome.rs`, `fx/switcher.rs`, `shell/mod.rs`, and `trusted/ticket.rs`.

**Atlas walkthrough Trash-to-Pictures correction (2026-11-13).** The integrated walkthrough previously restored a file into Trash, then used a screen-relative coordinate as if it were client-local to return Home. Its subsequent Pictures and `identify@v1` beats therefore operated on the empty Trash listing. The walkthrough now clicks Home at the correct client-local coordinate before opening Pictures and checks the compositor-reported Atlas title is `Home` and then `Pictures` before continuing. A fresh 177-frame run passed with both title assertions; frame 162 shows the selected `photo.png`, isolated thumbnail, and Atlas status `completed identify@v1 (org.aurora.magick)`. This corrects the evidence for the ImageMagick action route and refreshed integrated demo at `/tmp/atlas-daily-driver-acceptance-asserted/`.

## The long goal: bare metal

`--drm` is written and has never run on a display. `--probe-drm` reads connectors without
taking a seat and *has* run on real hardware here, but the modeset, scanout, cursor and
libinput are all unexecuted. Running it from inside a desktop session fails immediately,
because taking DRM master needs a seat and the session compositor holds it.

`harness/bare-metal` pre-flights everything checkable, refuses to launch while anything is
wrong, and leaves one log worth pasting back. It already found that this machine's user is not
in the `video` group.

This is the item that most changes what Aurora is, and it is gated on one session at a text VT.

---

## Not being built, and why

- **A display proxy to hold client connections across a compositor crash:** the other half of
  crash survival. Window layout comes back as a placement memory instead; the `wl_display`
  socket dies with the compositor, so clients exit. Deliberate: the proxy is a large piece of
  machinery for a case a supervised restart already handles adequately.
- **Security against a same-uid attacker:** domains, bus, controller and compositor all run as
  you. The isolation story holds against *confined apps*, not against the person running them.
  A user namespace even grants its owner `CAP_SYS_PTRACE` inside it, so a sandboxed process is
  *easier* to inject into than an ordinary one. Reproducible: `demos/ptrace-ancestry/run.sh`.
- **A tamper-proof log:** the log is tamper-*evident* only, because the hash chain is unkeyed,
  so whoever can write the directory can rewrite history and its anchor together.
- **Mapping a sandboxed app's paths back to host paths on drag-out:** the compositor can hand a
  guest Wayland drag source to the host, but Atlas does not yet expose `wl_data_device.start_drag`
  or a controller-mediated file transfer. Mapping a guest path directly to a host path would
  quietly undo the boundary the rest of the system maintains; a future export needs an explicit
  file-authority flow. A confined app's file drag out fails loudly instead.
- **An app store, and generations:** not in scope.


**Masonry startup restoration (2026-11-12).** A fresh Atlas process opened a saved Pictures folder in List mode even though its per-folder record contained Masonry mode and manual identity order. The first successful directory scan now applies the saved folder state after rows are committed, so identity order and selection can resolve against real entries. `harness/atlas-demo` exercises a card drag, asserts the saved order, starts a fresh Atlas process, and captures the restored Masonry view. The capture visibly shows `second.png` before `photo.png`; `test_atlas_frame` passes 10,431 checks and `make build` passes.

**Atlas regression and Masonry thumbnail verification (2026-11-12).** The refreshed `harness/atlas-demo` completed 210 frames at `/tmp/atlas-thumb-fixed/atlas.mp4` and `.gif`. It covers video midpoint/later seeks, Quick Look, controller-routed `preview-frame`, byte-verified copy and Trash restore, Masonry drag ordering and restoration after a new process, and `identify@v1`. The reopened screenshot at `/tmp/atlas-thumb-fixed/masonry-reopened.png` visibly shows isolated thumbnails for `photo.png`, `second.png`, and the representative video frame. The harness now asserts both PNG files reached the isolated thumbnail verb. This pass found and fixed an unspecified C++ argument-evaluation-order bug: a sibling lambda moved the gallery request before the authorization worker copied its path, silently denying Masonry image decodes. The Trash fixture now double-clicks the Place (single-click selects only) and uses the default home-cache filesystem so the user Trash entry matches the location chosen for deletion. It also excludes the hidden fixture `.local` directory when calculating visible file-row indices. `harness/atlas-focus` previously passed the real key-input checks for file-pane Tab advancement and continued/reversed component traversal. Physical-pointer and personal-media acceptance remain open.

**Live Atlas refresh (2026-11-12).** Rebuilt the normal `atlas` target (the executable selected by `apps/atlas/manifest.toml`) after the Masonry authorization fix, then launched it through the existing live controller as `win-atlas-94e29c38-fe3ae6`. The prior `win-atlas-94e29c38-b351eb` Atlas domain was stopped after the new launch succeeded, leaving the updated window available in the moved compositor for review. This verifies the production launch path and grant set; pointer, personal-media, and other hands-on acceptance items remain open.

**Rebuilt live demo capture (2026-11-13).** Rebuilt with `make build`, stopped the stale compositor process, and relaunched the isolated `harness/atlas-demo --live` fixture using the current binaries. Captured the desktop through Aurora's Wayland capture path at `/tmp/aurora-atlas-live.png` (1280×800). The frame shows Atlas, Deskbar, and the dock together. The window is ready for hands-on review; the image proves startup and presentation only, so interaction acceptance remains open.

**Refreshed live review and Atlas Tab behavior (2026-11-13).** Rebuilt with `make build`, replaced the nested review session whose controller was still running a deleted binary, and relaunched `harness/atlas-demo --live` with the current controller, compositor, and Atlas. The controller's live `apps` response includes Atlas's `indexed-provenance` column declaration. The compositor-native capture at `/tmp/aurora-atlas-review-current.png` (1280×800) shows the launched Atlas window, Deskbar, and application dock in the unobstructed desktop area. This confirms the current build starts and is presented; it does not close the hands-on acceptance queue. Source review confirms Atlas initially focuses the `files` pane, its list/icon/Masonry collections consume Tab to advance the selected item and reveal it, and yield at collection edges so ordinary Tab traversal continues from the current focus ring. The existing `harness/atlas-focus` interaction walkthrough covers startup focus, in-pane item traversal, and contextual forward/reverse component traversal; it was not rerun during this refresh.

**Current checkout revalidation (2026-11-13).** `make build` completed successfully and `git diff --check` reported no whitespace errors. The existing live demo wrapper and compositor processes are still running; a fresh compositor capture at `/tmp/aurora-atlas-live-current.png` shows the Atlas action bar and Deskbar/dock composition. This confirms the current checkout still builds and the review session remains available; it is not an interaction acceptance pass.

**Atlas focus walkthrough (2026-11-13).** Ran `harness/atlas-focus` against the current toolkit/compositor build. Both checks passed: Tab advances the selected entry in the initially focused files pane without moving the focus ring, and ordinary forward/reverse component traversal continues from the component that currently owns focus. This closes the scripted keyboard-focus check; physical keyboard review in the live nested desktop remains part of hands-on acceptance.

**Nano window identity and live launch (2026-11-13).** The Nano manifest passes its own app ID and title to the shared terminal binary, so the process publishes `org.aurora.nano` to the compositor and has a Nano title in switcher/Deskbar listings. The terminal keeps its normal shell defaults and accepts the existing `-e COMMAND` form. After rebuilding and restarting the isolated live demo, `controller apps` listed Nano as launchable; `controller launch org.aurora.nano` returned success and launched `/usr/bin/nano notes.txt` in the per-window domain `win-nano-b4745443-427ba6`. The compositor capture `/tmp/aurora-nano-live.png` shows the Nano frame and the Deskbar's `org.aurora.nano` row. `make build`, manifest validation, and `git diff --check` pass. This confirms launch and compositor identity; interactive editing/save review remains open.

**Live app-catalog refresh implementation (2026-11-13).** `Refresh Aurora apps` applies a changed manifest only when its diff does not widen consent and the app has no running window; removed apps are pruned only after their windows close. Launches and manifest-backed invocations share a catalog read/write gate with refresh, preventing a refresh from racing a just-starting launch, an in-flight verb, or an approved dropped-file preview. Grant-widening updates use a trusted review bound to the exact old/new manifest digests. New permission-bearing apps use a distinct trusted first-install review. It shows the app's display name and ID, requested access, executable and arguments, image hash, runtimes, file types, action schemas, events, settings, replicants, migrations, and full candidate manifest SHA-256. The digest is included in the compositor-signed request and rechecked at commit; an oversized review remains deferred. Grant-free windowed apps remain prompt-free. The explicitly unsandboxed launch mode defers permission-bearing installs because it has no session-bound consent flow. Non-Wayland device requests remain refused pending a supported device policy. The consent diff explicitly reviews unclassified manifest sections; version, image hash, descriptive metadata, category, and MIME associations remain non-consent changes as documented. Enabling shared persistent configuration or adding an accessibility service requires consent; removing either is a narrowing. Manifest source-line bookkeeping is excluded from the semantic comparison. `make build` and `git diff --check` pass after the install-review change. Live allow/deny, pagination, digest binding under mutation, and catalog refresh scenarios remain acceptance work.

**Dock catalog population recovery (2026-11-13).** Live capture showed the dock stuck on “loading applications…” despite successful `registry.apps@v1` replies. The compositor received new registry data but did not rebuild dock items when the catalog generation changed; that rebuild had only been tied to theme synchronization. The frame tick now rebuilds dock items on registry generation changes and updates its seen generation, so startup discovery and later app additions/removals reach the dock immediately. If a discovery worker disconnects without a result, the status changes from Pending to Failed rather than displaying a permanent loading message; genuine registry failures are logged. A fresh compositor release build and live isolated launch succeeded. The capture at `/tmp/aurora-atlas-catalog-fixed-later.png` shows Atlas, Aurora Terminal, Nano, and the Haiku apps populated in the dock after the registry reply. Catalog update/removal/running/consent scenarios remain for hands-on review.

**Trusted app-update consent (2026-11-13).** The earlier held-update report now leads to a dedicated compositor review for consent-widening manifest updates. The signed request includes the visible change list; controller refresh applies only when the canonical old and candidate manifest digests still match the reviewed pair, and it rechecks that no app window is running at commit time. A denial, dismissal, unavailable compositor, oversized change list, or active app leaves the loaded version in place. Prompts show up to six labeled change details per page (at most 96 characters each), across at most 12 sequential pages; longer descriptions are split into labeled parts. Changes beyond that page cap remain deferred rather than being silently omitted. Concurrent refresh requests are serialized. Ordinary approvals reject manifest-page metadata, and compositor/controller parsers bound change labels to 24 Unicode characters. Controller, compositor, and full `make build` builds plus `git diff --check` pass. Mutating published surface actions are now marked destructive for agent policies and require a correlated trusted approval before the controller dispatches them; action grants are checked against the current manifest. The current binaries were relaunched through the isolated live demo as `win-atlas-94e29c38-0931cb`; `/tmp/aurora-atlas-current.png` shows Atlas and the populated application dock. Interactive review of allow, deny, running-app, and unavailable-compositor cases remains open.

**Unobstructed personal-media review setup (2026-11-13).** The live Atlas window is now visible without the overlapping Kitchen Sink window. Its Home listing shows the `Videos` folder; `sparkle-wave.mp4` is staged under Atlas's private domain data at `Videos/sparkle-wave.mp4`, while the original in Downloads is unchanged. Capture `/tmp/aurora-atlas-review-final.png` confirms the Atlas window and populated Deskbar/dock are presented in the compositor. This is review setup only: opening the folder, selecting a timestamp, and decoding the user's clip have not yet been verified interactively.

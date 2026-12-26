# harness

Scripts that bring up the Phase 0 demos and report what the host has. They are
bash, need no root, and install nothing. Anything they build or run lives under
`${XDG_CACHE_HOME:-$HOME/.cache}/aurora`.

## Scripts

### `toolchain-report`

Read-only. Prints a markdown table with the columns Tool | Needed for |
Version | Status. That table is the source for the root README version table:
paste it as printed. `--help` says the same.

Exit status is 0 when nothing in the blocking set is missing, and 1 otherwise.

Blocking (exit 1 if any is missing):

- a terminal (or `AURORA_TERMINAL=none`, which means smallvil runs alone)
- a host display session (Wayland or X11)
- `git`, `cargo`, `rustc`, `pkg-config`
- the Ginux source: `ginux/upstream/Cargo.toml`, or `GINUX_SRC` if set

Later (listed, reported, does not change the exit status): these serve the
deferred bootable-kernel path (see "Deferred: the bootable-kernel path" below)
and eventual bare metal, not the userspace Ginux build.

- `qemu-system-x86_64`, with a version floor of 10 or newer. Below 10 its
  status is `FAIL (below version floor)`. The floor is still checked and
  reported, but a failing QEMU does not change the exit status, because QEMU is
  not blocking.
- `/dev/kvm`
- both OVMF files under `/usr/share/qemu`
- the Rust target `x86_64-unknown-uefi`
- `capnp` (decision 0001 leaves Cap'n Proto versus a custom IDL open until
  Phase 3), `virglrenderer`, `zig`, `ninja`, `cmake`

Advisory (reported, does not change the exit status): `go`, `gcc`,
`/dev/dri/*`, `nvidia-smi`.

The terminal row follows `nested-up`: `AURORA_TERMINAL` if set, otherwise the
first installed of foot, ghostty, konsole, gnome-terminal, xterm.

Virglrenderer is found by pkg-config, or by `ldconfig -p` at
`/usr/sbin/ldconfig` (not on a user's PATH). The runtime library is installed
here, but the `-devel` package is not, so pkg-config cannot see it.

### `nested-up`

Goal: Smithay's `smallvil` runs as a window on the current desktop, and a
terminal runs inside it when one is available.

Steps:

1. Preflight: `XDG_RUNTIME_DIR` is set; `git`, `cargo`, `pkg-config` are on
   PATH; a Wayland or X11 host session exists; the terminal is chosen (below).
   Each failure names what is missing.
2. Clone Smithay into the cache if there is no checkout. A directory without
   `.git` (an interrupted clone) is removed and cloned again. Fetch unless
   `AURORA_OFFLINE=1` or `SMITHAY_REV` is a full commit that is already present.
   Check out `SMITHAY_REV`, which is a branch for now (see the TODO in the
   script).
3. `cargo build` smallvil into the cache target dir.
4. Start smallvil. Wait for the new `wayland-N` socket it creates.
5. Start the terminal with `WAYLAND_DISPLAY` set to that socket. With no
   terminal, smallvil runs alone.

Terminal choice:

- `AURORA_TERMINAL=<command>`: use it. If it is not on PATH, the script stops.
- `AURORA_TERMINAL=none`, or `--no-terminal`: run smallvil alone. This is how
  to run the Nvidia check without a terminal.
- unset: use the first of foot, ghostty, konsole, gnome-terminal, xterm that is
  on PATH. If none is found, the script warns and runs smallvil alone.

Stop with Ctrl-C, or close the smallvil window. Both exit 0.

### `ginux-up`

Goal: build the Ginux userspace kernel from its own source tree, with upstream's
Makefile, check host readiness, and start a managed domain.

Ginux is a configurable userspace kernel for isolated Linux compatibility
domains. It runs as an ordinary Linux process. Its source is the
`ginux/upstream` submodule, pinned at `3f2fe7df`. Nothing in `ginux-up` uses
QEMU, KVM, OVMF, an ESP or an Alpine rootfs.

Steps:

1. Source check. `$GINUX_SRC/Cargo.toml` and `$GINUX_SRC/Makefile` must exist.
   `GINUX_SRC` defaults to `ginux/upstream`. If the source is absent, the script
   names the submodule and `git submodule update --init ginux/upstream`, and
   stops.
2. Host tools: `make`, `cargo`, `rustc`. Missing tools are named.
3. `make doctor` in the source tree. This is advisory: its result is printed,
   and the build still runs. `GINUX_SKIP_DOCTOR=1` skips it.
4. `make build` in the source tree. This runs cargo for `x86_64-unknown-linux-gnu`,
   release, for the crates ginux-init, managed-payload, baseline-runner,
   runtime-fixture and process-native-fixture. The script then checks that
   `target/x86_64-unknown-linux-gnu/release/ginux` exists and is executable.
   The build writes to the submodule's own `target/` directory.
5. Start a managed domain. Not implemented. The script stops with exit status
   3 and names the unknown. See "Domain start" below.

Exit status: 0 would mean a domain started, which the script cannot do yet. 3
means the build passed and the domain step stopped. 1 means a failure. 2 means
a bad argument.

Log: `$XDG_CACHE_HOME/aurora/ginux/ginux-up.log` (default `~/.cache/aurora/ginux`),
overwritten on each run. It holds the output of the run, so a run leaves
evidence for `demos/`.

#### Domain start

The upstream forms found so far do not settle how to start a managed domain
from the host:

- `ginux launch <config> <root> [--result-file <path>]` is documented in the
  upstream README under "Configured native launch". It needs chroot and
  credential-change privileges, so it needs root. This harness does not use
  root. It also needs `profile = "balanced"` and `backend = "ptrace-native"`,
  and a host root directory.
- `ginux lifecycle <config>` and `ginux domain <config> <fixture>` are used by
  `scripts/test-domain.sh`, which runs inside the Rocky host VM through
  `with-rocky-host.sh`. The upstream README says that VM runs under QEMU TCG.
  Host-side use of these commands is not documented.

The Makefile targets that exercise domains are `demo-gate-4` and `test-domain`.
Their domain configurations (for example `config/domain-gate4.toml`) name a
Rocky root, and building that root needs Docker.

`ginux-up` does not pick one of these. Once the host invocation is confirmed in
upstream, it is added to the script as step 5.

#### Deferred: the bootable-kernel path

The earlier `ginux-up` built `GINUX.EFI`, booted it under QEMU/KVM with OVMF,
attached an Alpine root, and opened a serial console. That path is no longer
part of Phase 0. Upstream keeps the UEFI kernel at the tag
`bootable-kernel-final` (branch `bootable-kernel`). Bare metal remains a
project goal, and this path returns when that work does. See
`contracts/decisions/0005-ginux-retarget.md`.

## What blocks each script on this host

Verified 2026-11-06 on openSUSE Tumbleweed-Slowroll, kernel 7.2.5-1-default.

| Script | Status today |
|---|---|
| `nested-up` | The terminal is not blocked. foot is the plan's named terminal and is not installed. ghostty, konsole, gnome-terminal and xterm are installed, and `AURORA_TERMINAL` selects one. The nested run is UNTRIED, not blocked. |
| `nested-up` | The host session is present (Wayland, `wayland-0`, with `XDG_RUNTIME_DIR=/run/user/1000`). Smithay is not yet built or tested here. |
| `ginux-up` | The source `ginux/upstream/Cargo.toml` is present, pinned at `3f2fe7df`. `make build` has not been run here, and `make doctor` has not been run here. Neither result is known. Step 5 (domain start) is not implemented. |
| `toolchain-report` | Exit 0 on 2026-11-06: every blocking item is present (ghostty auto-detected; Wayland; Ginux source at `ginux/upstream`). Later rows (QEMU 11.1.1, KVM, OVMF, the UEFI target) are present and do not block. |

`capnp` and `zig` are not installed. Both are listed for later phases, so they
do not block. `ninja` and `cmake` are present and only needed to build
virglrenderer from source.

## Phase 0 demo

The Phase 0 demo that exists as a script is `nested-up`:

1. `harness/nested-up` opens the smallvil window on the host desktop with a
   terminal inside it. foot is the plan's named terminal. It is not installed,
   but ghostty, konsole, gnome-terminal and xterm are, and `AURORA_TERMINAL`
   selects one. Run `harness/nested-up --no-terminal` for the Nvidia check.

Neither step has run successfully on this host yet. The nested run is UNTRIED,
not blocked.

The Ginux track has no Phase 0 exit demo yet. The old demo, "dropping into an
Alpine shell on Ginux", is void under decision 0005, and its replacement is not
defined. It must be restated before Phase 0 closes.

## What is not verified

- Smithay's `smallvil` path and package name. The script looks in
  `smallvil/` and `examples/smallvil/`. Confirm on the first run.
- The `SMITHAY_REV` branch. It is not pinned.
- The system library list checked by `nested-up`. It is advisory.
- `nested-up` has never run. The terminal auto-detect order, the start of the
  terminal under `WAYLAND_DISPLAY`, and the window-close and Ctrl-C exit path
  (both exit 0) are all untested.
- `xterm` is an X11 client. Inside a Wayland-nested smallvil with `DISPLAY`
  unset, it is expected not to connect. Only the auto-detect fallback reaches
  it, and that path is untested.
- `AURORA_OFFLINE=1` and the skip for an already-present pinned commit are
  untested. `cargo` still needs the network for crates, so `AURORA_OFFLINE`
  covers git only.
- Whether `ginux-up` step 4 (`make build`) succeeds on this host. It has not
  been run, and `ginux-up` has not been run at all.
- Whether upstream's `make doctor` passes on this host. Its checks include
  `docker`, `qemu-system-x86_64`, `hdiutil` and a macOS arm64 reference host,
  so it may report problems here. Those problems would not block the build.
- The host invocation that starts a managed domain. Upstream documents
  `ginux launch` (which needs root) and `ginux lifecycle` and `ginux domain`
  (which are used inside a Rocky VM). None is confirmed for a host process
  without root. Until one is, `ginux-up` stops at step 5.
- The Ginux submodule's commit is pinned at `3f2fe7df`, and no pin-bump policy
  exists (decision 0005 leaves it open). Whether the `.gitmodules` entry and the
  submodule addition are committed is for git to confirm.
- Upstream's own test harness runs a Rocky host under QEMU TCG. This is a
  property of upstream's tests, not of `ginux-up`. Whether that counts as
  "deferred QEMU" in the project plan is not yet decided.
- Whether the nested compositor runs on the RTX 4090 with driver 580.178.04.
  The Phase 0 Nvidia check depends on this run.

## Capture (`harness/capture`)

`aurora-capture` is a Wayland client that requests frames over
`ext-image-copy-capture-v1` and writes a PNG. Built because host-compositor
screenshots of a nested compositor come out blank, and because Phase 8 needs a
screenshot regression harness.

`--list` prints a compositor's globals and says whether it can be captured at
all. That is the question to ask first.

**One compositor on this host can be captured: `aurora-compositor`**
(`compositor/`, run with `--headless`). Verified 2026-11-06:

| Compositor | Advertises the protocol | Delivers frames |
|---|---|---|
| aurora-compositor `--headless` (nested-up `--compositor aurora --headless`) | yes | **yes** — 1280x800 with a ghostty window, 918 distinct colours, 5 of 5 captures succeeded |
| aurora-compositor, winit window | yes | not verified: the host screen was locked and the winit window blocked in `eglSwapBuffers` |
| KWin (host, `wayland-0`) | no | n/a |
| smallvil (nested) | no | n/a |
| anvil (nested) | yes | **no** — `frame.fail(Unknown)`; upstream comment says "Anvil doesn't implement actual capture" |

The client was verified first against a scratch-patched anvil that wrote a
known pattern: 1856x1160, 0 mismatches across 2,152,960 pixels (channel order,
row order, pixel layout). It has since been checked against a real render: see
`harness/capture/README.md`.

Frame capture was a **Phase 4 compositor deliverable**; `compositor/` is the
first step, with the gaps listed in `compositor/README.md`. Phase 8's
regression harness has its mechanism: `--headless` needs no host window.

Not handled: padded strides, multiple outputs, cursor capture, dmabuf, rotated
outputs.

`nested-up` gained `--compositor smallvil|anvil|aurora` (and `--headless[=WxH]` for aurora). Anvil needs
`--no-default-features --features winit,egl`; its defaults (udev, x11,
xwayland, libei) are off.

## Atlas review

`harness/atlas-focus` exercises the actual window key path on a headless compositor. It asserts
that Tab leaves focus in the file pane while its cursor advances, and that ordinary Tab / Shift+Tab
traversal continues from the filter field's current focus ring. Run it after building the `atlas`
target and `compositor/target/release/aurora-compositor`.

`harness/atlas-demo` records an Atlas walkthrough in a headless Aurora
compositor. The Atlas UI client runs directly in the fixture home; preview
decoder verbs go through the private controller and isolated domain runner.
Build its dedicated review binary first with
`cmake --build kits/build --target atlas-review -j4`. That binary alone accepts
`AURORA_ATLAS_REVIEW_ACTION_DELAY_MS`; the harness sets a 500 ms delay on the
first app-action request and leaves the menu open for three seconds to cover the registry
request timeout. The current 135-frame capture at `harness/atlas-demo-out/atlas.mp4`
shows the Preview pane and Quick Look each selecting 0:03 / 0:04 and rendering a frame distinct
from the 0:02 midpoint, then the pending **Finding actions…** row refreshing to **10 actions**,
the populated verb list, and a completed action. It also calls Atlas’s publisher-scoped `preview-frame`
action through the controller at 1.25 seconds and captures the ready status after the isolated decode. The normal `atlas` executable does not contain
this review-only delay seam.

`harness/atlas-drop-review` composes host and guest headless compositors, launches Atlas
through the real controller using the executable from `apps/atlas/manifest.toml`, and drags a
host file into its file pane. Build the launched target with
`cmake --build kits/build --target atlas -j4` first. It verifies that the compositor grants a
regular host file read-only to the Atlas window, then captures the resulting temporary mount in
Atlas at `atlas-drop-review-out/granted-drop.png` and `allowed-drop.png`. It opens the file's
context menu, selects **Release access to this drop**, waits for controllerd to confirm the
unmount, and captures Atlas back in its private Home at `revoke-menu.png` and `revoked-drop.png`.
A regular file does not need a second prompt; directory and read-write drops use the separate
approval flow. The harness also drops a directory, approves the compositor prompt, captures the
mounted folder in Atlas at `directory-granted.png`, opens it and captures its child file at
`directory-contents.png`. It then opens the Preview pane, selects a PNG inside the mounted
directory, captures Atlas waiting on isolated-decoder approval, approves it, and captures the
rendered preview at `directory-preview-pending.png` and `directory-preview.png`. Finally it releases the
directory from the item menu and captures the return to private Home at `directory-revoked.png`.
This covers temporary browse and decoder grants, plus the controller's short-lived
approval-preflight run while preserving the launched window's mount namespace.
The normal compositor capture deliberately omits the trusted prompt overlay, so the pending
capture shows Atlas waiting. For this isolated review run only, `--dump-overlay` writes the
compositor's own final prompt frame to `directory-approval-overlay.png`; the harness retains that
image and then approves through the headless test-input keyboard path. Never enable this dump for a
normal user session: it is an intentional read channel for trusted prompt contents.
The reel captures the sort menu, preview pane, README preview, video Preview pane and Quick
Look each at their midpoint and selected 75% timestamp, the controller-routed `preview-frame` action, file context menu, sidebar
navigation, divider drag, the PNG **More actions…** group (discovery starts only when the group is selected), the pending and ready app-action row states in the same open menu, the focused registry verb list, and a successful ImageMagick `identify@v1`
invocation to `harness/atlas-demo-out/atlas.mp4` and `.gif`,
with the full desktop composition including Deskbar. `--live` opens the
compositor as a window on the current desktop and launches Atlas through
controllerd in its own isolated window domain. It uses a private bus socket,
separate from the desktop session bus, and grants the manifest's declared
window capabilities. The scripted fixture derives file row positions from
the number of directories, so the optional Videos folder cannot shift a later
click onto the wrong file.
When ffmpeg is available, it creates a deterministic four-second video and a valid PNG action-menu fixture under `~/Pictures`, then invokes its read-only `identify@v1` action,
seeds it into the fixture's `~/Pictures` and `~/Videos`, and captures both the
Preview pane and Quick Look decoding first at 50% and then at 75%. The scripted scrubber and action
coordinates are derived from the compositor-reported client size. In `--live` mode, the harness
copies it into that window's private `~/Pictures` and `~/Videos` folders and
mounts a separate read-only copy at `/run/aurora/drops/1/review.mp4`. Use
**Ctrl+L** to open `/domain/data/Videos` or `/domain/data/Pictures`; in Masonry,
the clip demonstrates its representative midpoint thumbnail, and Quick Look's
scrubber plus **Preview frame** selects and decodes any timestamp. The drop copy
supports the controller-mediated preview route independently. No host home
directory is granted to the app. `--live` also gives the compositor and
controller a private per-session drop socket. Drag a file from the host desktop
onto the Atlas window to review the incoming read-only drop; Atlas can browse
the mounted file under `/run/aurora/drops/` while the drop is live. A single
regular file dropped read-only is authorized by the explicit drag gesture and
does not open a second prompt. Drop a folder to review the compositor approval
prompt; approval is required because it grants access to the folder's contents.
Read-write drops also require approval. The live controller uses the nested compositor's trusted socket for media-preview
approval dialogs, with `aurora-preflight` to identify the requesting domain.
Close the compositor window to stop the review session and clean up its
temporary services. Set `AURORA_UI_SCHEME=light` to record the light palette;
the harness forwards that setting into its temporary app wrapper. Set
`ATLAS_DEMO_VERBOSE=1` to print injected input replies and `ATLAS_DEMO_KEEP=1`
to retain the fixture, runtime, and service directories for troubleshooting.

`harness/atlas-drop-preview` exercises the controller-owned drop route with two
separate Atlas windows: one allows the isolated FFmpeg preview and one denies
it. It verifies the timestamped frame reply, absence of the host path in both
replies, and release of each drop through Atlas's bus service. It uses the same
private drop-socket protocol as the compositor; it does not simulate a host
pointer drag, so live drag/drop presentation and browsing remain review items.

For Atlas's live host-drop review, run `harness/atlas-demo --live` on a Wayland
desktop. From the host desktop, drag a regular file onto the Atlas content pane.
The explicit drag grants one read-only file without another prompt. Confirm Atlas
navigates to the grant's parent, selects the dropped item, and keeps the
**Temporary read-only access** status. Open the item's context menu and choose
**Release access to this drop**; confirm Atlas leaves the revoked mount and returns
to its private Home. Then drag a folder from the host desktop and approve the
compositor prompt. Confirm the entire folder is accessible read-only and revoke
the drop from one of its rows. Repeat with two files and revoke from either row.
The DnD transport,
grant/deny decision, and host-path redaction are covered by the compositor's
`dnd` integration suite; this live sequence checks Atlas's own navigation and
revocation presentation.

Reel encoding uses ffmpeg's built-in MPEG-4 encoder so the capture works when
the optional `libx264` encoder is absent. Output dimensions are rounded to the
even sizes required by `yuv420p`. If encoding fails, the script reports that
failure and retains the PNG frames rather than treating an empty MP4/GIF as a
successful review artifact.

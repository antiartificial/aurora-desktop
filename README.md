<img src="branding/png/128.png" alt="" width="96" align="right">

# Aurora

**A desktop where every action is a typed verb, every program runs in a sandbox
built for that one action, and every file remembers who made it.**

It runs nested inside another compositor. It does not boot. See
[Limits](#limits).

📄 **[Illustrated overview](https://antiartificial.github.io/aurora-desktop/)** ·
🗺 **[Roadmap](ROADMAP.md)** ·
🎨 **[Atlas design spec](https://antiartificial.github.io/aurora-desktop/atlas-design.html)** ·
⚡ **[Performance architecture](https://antiartificial.github.io/aurora-desktop/performance-architecture.html)**

---

## What this does for you

Most desktops answer "can this program open that file?" with a yes or no about
*you*. Aurora answers it about *this one action*.

**Open a photo in an editor and the editor gets the photo.** Not your home
directory, not your SSH keys, not the rest of the folder. A bubblewrap sandbox
with its own subordinate uid, granted exactly one input file and one output
file, destroyed when the verb ends.

```sh
aurora open /tmp/photo.png --verb resize@v1 --app org.aurora.lumen --arg width=300
```

**Then ask the file who made it, and check the answer.**

```console
$ controller provenance /tmp/photo.resize.png --verify
app     org.aurora.lumen
verb    resize@v1
grants  ro /tmp/photo.png, rw /tmp/photo.resize.png
chain   verified (event 4812, anchor ok)
```

That is not a log line someone wrote. It is a file attribute plus an event in
a hash-chained log, and `--verify` recomputes the chain.

**Hand the same system to an agent and nothing changes.** The MCP tools the
gateway exposes are generated from the same manifests apps use, so an agent
gets exactly the verbs a person gets, with the same grants, the same
provenance, and destructive calls stopping at a human.

**Give a program a file by picking it, not by configuring it.** The powerbox
draws the chooser outside the asking program. The program never sees a path it
was not given, and a confirm is drawn by the compositor itself, so a client can
neither read it nor forge it.

**Ask what the system did, and what it has.**

```sh
aurora activity                        # replay everything the system did
aurora query run images-today --watch  # stream new files as they are made
```

---

## Show, don't tell

Every claim here has a demo that starts a real stack, asserts on decoded
output, and exits non-zero when it is wrong. They are the regression suite.

```sh
make demos          # all 25
demos/full-stack/run.sh
```

| run this | and you will see |
|---|---|
| `demos/full-stack/run.sh` | a verb invoked, a domain built and destroyed, the output decoded and its provenance verified |
| `demos/kitchen-sink/run.sh` | Haiku's **unmodified** Interface Kit, compiled in place, driven through real widgets |
| `demos/drag-drop/run.sh` | files and rich text crossing in and out of Aurora, and a sandboxed app's paths **withheld** from the host |
| `demos/file-export/run.sh` | single-file read-only export staged under `$XDG_RUNTIME_DIR/aurora/exports` with `access=staged`, `provenance.exported`, and missing-grant refusals |
| `demos/batch-verbs/run.sh` | `inputs[]` batch verbs across Lumen, ImageMagick, and ffmpeg with multi-input provenance and single-cardinality refusal |
| `demos/transactions/run.sh` | btrfs snapshot transaction diff/commit/discard (loud refusal on non-btrfs), attested agent domains, and taint barrier + explicit declassification |
| `demos/ptrace-ancestry/run.sh` | the system demonstrating its own weakness: why a sandboxed process is easier to inject into than an ordinary one |
| `demos/crash-survival/run.sh` | the compositor killed with `-9` and coming back with its scale, background, dock and font |
| `demos/buffer-pool/run.sh` | a client's buffer pool refusing to show a frame the app never drew |
| `demos/resize-storm/run.sh` | a drag costing 2 window reallocations instead of 43 |
| `demos/wallpaper-occlusion/run.sh` | a translucent fullscreen surface leaves wallpaper motion running; an opaque fullscreen surface pauses and resumes it |

---

## The programs

| | |
|---|---|
| **Atlas** | A file manager with icon, list, and masonry views; async isolated media previews; recoverable Trash; and staged file operations. Stages 0–11 are implementation-complete; stages 0–1 are accepted, while live visual, interaction, security, and performance acceptance remains for stages 2–11. To extract a middle video frame, open Quick Look or the Preview pane, scrub to 50%, and choose **Preview frame**; any other timestamp works too. See the [design and acceptance checks](docs/atlas-design.md) and [roadmap](ROADMAP.md). |
| **aurora-chooser** | The powerbox picker: a graphical file chooser drawn outside the program asking for the file, sharing Atlas's browsing model. |
| **Lumen** | The image app, and the worked example of a manifest app: verbs in, verbs out, provenance on everything. |
| **The Haiku apps** | Haiku's real Interface Kit as Wayland clients: browser, controls, kitchen sink, layout, list, menu, text, ledger. |
| **Aurora Terminal** | First-party terminal UI with a bundled libvterm emulator and PTY session. Its child receives xterm-256color/truecolor capabilities matching the renderer and runs inside its own app domain. |
| **ImageMagick, ffmpeg** | Third-party binaries as domain apps, their output checked by decoders that never ask the tool what it produced. |
| **The agent gateway** | MCP tools generated from manifests, with effect-class policy. |
| **Deskbar and dock** | Window list with close, bring-to-front and show-desktop; app launching; the capability indicator that lights when something holds a grant. |

## The systems underneath

| | |
|---|---|
| **The bus** | Typed envelopes. Identity is stamped from kernel facts, never from what a client claims. Capability handles, sealed-memfd segments. |
| **Domains** | One bubblewrap sandbox and one subordinate uid per action. Grants revoked on exit. cgroups. |
| **Chronicle** | An append-only, hash-chained log of everything the system did, with invariant-checked replay, feeding both `aurora activity` and the live-query index. *(Named in decision 0032; `buslog` and `aurora activity` remain permanent stable aliases.)* |
| **The powerbox** | Grants created by a human gesture, carried as single-use HMAC tickets, redeemed once. |
| **The trusted path** | Prompts drawn by the compositor, excluded from client captures, with an arming delay so a stray keystroke cannot answer one. |
| **The compositor** | Real dual-Kawase glass, Flip 3D, fractional-scale HiDPI, decorations with edge resize, XWayland, IME, clipboard and drag-and-drop bridged both ways with the host. |
| **The toolkit** | `aurora::ui`: damage-tracked software rendering, columns that drop rather than clip, motion as a table of values. |

---

## Quickstart

```sh
make desktop        # build everything, start the stack, open the desktop in a window
```

`make` on its own lists the rest (`make up`, `make test`, `make demos`, `make
env`, `make icon`). Right-click the desktop for a menu; **Settings** sets
scale, background, dock, font and keyboard. `auroractl status` shows the
services.

---

## Limits

Stated here for the same reason they are stated in the code.

- **It has never booted.** There is a DRM/KMS + libinput backend (`--drm`,
  [`docs/bare-metal.md`](docs/bare-metal.md)), and `--probe-drm` has read this
  machine's connectors for real, but the modeset, scanout, hardware cursor,
  real input, VT switching and hotplug have never run.
- **One uid owns everything.** Domains, bus, controller and compositor all run
  as you. The security story holds against *confined apps*, not against you.
- **A domain is easier to hijack than an unsandboxed process.** A user
  namespace grants its owner `CAP_SYS_PTRACE` inside it, so a same-uid stranger
  can inject into a sandboxed process but not an ordinary one.
  `demos/ptrace-ancestry/run.sh`.
- **The log is tamper-evident, not tamper-proof.** The hash is unkeyed, so
  whoever can write the directory can rewrite history and its anchor together.
- **The compositor survives a crash; its clients do not.** Window layout comes
  back as a placement memory only: the `wl_display` socket dies with the
  compositor, so clients lose their connection and exit.
- **X11 clients are not HiDPI.** They get client scale 1: right-sized at any
  output scale, soft above 1.
- **A window can do anything the Wayland protocol allows.** A dock click
  launches an app in its own domain with `device:wayland` and what its manifest
  declares, but the display grant is wide (decision 0014).
- **A sandboxed app cannot drag a file out.** Mapping its in-domain path back
  to a host path would undo the boundary, so it refuses loudly instead.
- No app store, no generations.

---

## Status

A research prototype that demonstrates mechanisms and measures their limits.
It is not a security boundary against a same-user attacker, and it does not
boot. Both are on purpose, for now.

Current test surface: **451 compositor tests**, **78 kits CTest targets** carrying
about 12,200 checks, **56 Go packages** across 17 modules, and **25 demos**.
`make test` runs `make standalone`, the compositor suite, and the Go modules;
`ctest --test-dir kits/build` runs the kits; `make demos` runs the demos.

### Open questions

- **Chronicle naming (resolved by decision 0032).** The append-only hash-chained provenance log is officially named **Chronicle**, with `bus/buslog`, `bus.log@v1`, and `aurora activity` kept as permanent stable aliases.

---

## Layout

```
bus/          busd, capabilities, segments, hash-chained log, replay checker
controller/   verb invocation, grants, approvals, provenance
compositor/   Wayland compositor, glass, dock, Deskbar, trusted path   (Rust)
kits/         BeOS primitives, Haiku's real Interface Kit, aurora::ui  (C/C++)
shell/        launcher, powerbox picker, activity and query views
adapter/linux bubblewrap domains, subordinate uids, cgroups, snapshots
index/        indexd and saved live queries
gateway/      MCP tools from manifests, effect-class policy
supervisor/   restart policy, bus-level health checks
apps/         lumen, the Haiku apps, the ImageMagick and ffmpeg wrappers
branding/     the icon, and `make icon` to install it
contracts/    32 decision records and the theme contract
docs/         the design specs, and the site
```

## Reading the reasoning

- [Illustrated overview](https://antiartificial.github.io/aurora-desktop/) — architecture diagrams and design notes
- [`ROADMAP.md`](ROADMAP.md) — what is built, next, and deliberately not being built
- [`docs/atlas-design.md`](docs/atlas-design.md) — the file manager, specified before it is built
- [`docs/performance-architecture.md`](docs/performance-architecture.md) — the frame budget, measured
- [`docs/visual-system.md`](docs/visual-system.md) — the glass design system
- [`contracts/decisions/`](contracts/decisions/) — 32 records, each saying what it left undecided

## Building

Go workspace (13 modules), Rust for the compositor, CMake + Ninja for the kits.
`./aurora-up` builds everything. The Haiku kits compile Haiku's source **in
place**, with nothing vendored, so `kits/CMakeLists.txt` wants `HAIKU_SRC`
pointing at a Haiku or [VitruvianOS](https://github.com/VitruvianOS/Vitruvian)
checkout. Without it the rest still builds and the Haiku targets are skipped.

Needs: Linux, `bwrap`, cgroup v2, an entry in `/etc/subuid`. openSUSE with an
NVIDIA GPU under KWin is the current validation host; Linux distribution
differences such as certificate-store layout live behind `adapter/linux`.

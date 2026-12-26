# apps/

App manifests for aurora. Each subdirectory holds one `manifest.toml`, written against manifest schema v0 (`contracts/manifest/`, decision 0002).

| App | Kind | Verbs |
| --- | --- | --- |
| `lumen/` | toy native image app | `resize@v1`, `export@v1`, `histogram@v1` |
| `ffmpeg/` | wrapped CLI media tools | `transcode@v1`, `poster@v1`, `frame.thumbnail@v1` |
| `build/` | wrapped CLI tool (the host's `cc`) | `compile@v1`, `verify@v1`; the output's provenance records the compiler and flags (`demos/build-verb/run.sh`) |
| `magick/` | wrapped CLI media tools | `convert@v1`, `thumbnail@v1`, `pdf.thumbnail@v1`, `icon.rasterise@v1` |
| `browser/`, `controls/`, `text/`, `list/`, `menu/`, `layout/`, `kitchensink/` | windowed Haiku apps (`org.aurora.haiku.*`) | none: launched from the dock by `registry.launch@v1` into a domain with `device:wayland` and whatever `[capabilities]` declares (decisions 0012, 0022) |
| `terminal/` | first-party Aurora terminal backed by the bundled libvterm and PTY session; its child receives `TERM=xterm-256color` and `COLORTERM=truecolor` to match the emulator | windowed app launched into its own domain with `device:wayland`; its shell inherits the domain's private home and grants |
| `nano/` | Nano editing session hosted by Aurora Terminal | windowed app with a fixed manifest command (`/usr/bin/nano notes.txt`) and `device:wayland`; startup arguments are part of the consent diff |
| `haiku_ledger/` | Haiku bus service, no window | `add@v1`, `total@v1`, `list@v1` (served on the bus, not through `run`) |

These are manifests only. The toy app's code (Lumen) comes later, in Phase 5. The `image_hash` values are all-zero placeholders because no app images exist yet.

Atlas sets `capabilities.persistent_config = true` so folder views, column widths,
Places bookmarks, and manual Masonry order survive its per-window domain teardown.
The controller mounts one user-owned config tree for `org.example.atlas` into
each Atlas window. Same-app windows share these preferences; their home, data,
cache, runtime socket, and process identity remain isolated per window.

The Haiku Browser's **Network demo** button requests `example.com`, which its
manifest grants, then `example.org`, which is intentionally ungranted. The
window shows both outcomes; the Deskbar's network line shows the proxy's
allowed and refused host events for the browser's launch domain.

For wrapped tools the manifest is a declaration, not a guarantee. It is enforceable only because the tool runs in a domain granted exactly its declared inputs and outputs (0002).

Check them with:

```
cd contracts/manifest
go run ./cmd/manifest validate ../../apps/lumen/manifest.toml
```

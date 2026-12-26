# aurora-compositor

The Wayland compositor, Phase 4 first step. A small Smithay compositor whose
point is **frame capture that returns real pixels** over
`ext-image-copy-capture-v1`. It closes the gap that blocked recorded demo
evidence: no compositor on the dev host could be captured (see
`harness/capture/README.md`).

It is not Compositor v0. It is smallvil plus a working capture path.

## What exists

- Core: `wl_compositor`, `wl_subcompositor`, `wl_shm`, `xdg_shell` (move and
  resize grabs, popups), `wl_seat` with keyboard and pointer, `wl_output`,
  `zxdg_output_manager_v1`, `wl_data_device_manager`. Derived from Smithay's
  `smallvil` at the pinned revision.
- `ext_output_image_capture_source_manager_v1`: a client can pick the output
  as a capture source.
- `ext_image_copy_capture_manager_v1`, implemented (`src/capture.rs`):
  - the `Session` is kept alive; it is not dropped after the constraints;
  - constraints: the output's current mode size, shm `Xrgb8888` and `Argb8888`;
    they are updated on resize, and a frame whose session size no longer
    matches is failed with `buffer_constraints`;
  - `frame` queues the request; on the next rendered frame the framebuffer is
    read back (`ExportMem::copy_framebuffer`, GL read-back), written into the
    client's shm buffer (stride and offset honoured), and only then is
    `ready` sent. Any failure sends `failed`, never a blank success;
  - reported transform is `Normal`; damage is the full buffer.
- Two backends, both through the same render and capture path (`src/render.rs`):
  - winit (default): a window on the host session.
  - `--headless[=WxH]` (default 1280x800): no host window. Surfaceless EGL, an
    offscreen texture, a 16 ms timer for frame callbacks.
- Smithay is a git dependency pinned to rev
  `65aa86fa5236e41775c313408102a5d5c2d1e2ca` in `Cargo.toml`, recorded in
  `Cargo.lock`. That is the same commit `harness/nested-up` checks out for
  smallvil and anvil.

## Run

    cargo build --release                      # in compositor/
    harness/nested-up --compositor aurora      # winit window, plus a terminal if found
    harness/nested-up --compositor aurora --headless=1280x800
    compositor/target/release/aurora-compositor [--headless[=WxH] | --drm[=CARD]] [-c COMMAND]

`--drm` runs on a bare TTY (DRM/KMS + libinput); it is written but not yet
run on a display, see [docs/bare-metal.md](../docs/bare-metal.md) for the test
recipe. It is mutually exclusive with `--headless`.

The compositor prints `aurora-compositor: socket wayland-N`. Capture with:

    harness/capture/target/release/aurora-capture --display wayland-N -o shot.png

Run a terminal inside it with `WAYLAND_DISPLAY=wayland-N ghostty` (unset
`DISPLAY` so it uses Wayland).

## Glass and the switcher (Phase 1's look, ported)

Code: `src/fx/`. Parameters and shaders: `contracts/theme/` (`aurora-glass.toml`, `shaders/{down,up,glass,card}.frag`). Evidence: `demos/phase-1/`.

- **Glass.** With `glass.enabled`, the scene is composed in an offscreen texture, window by window from the back. Before each surface is drawn, the scene below it is blurred and drawn under its rectangle: a **dual-Kawase blur** (Bjorge's kernel: 5-tap downsample, centre x4 plus four diagonals, /8; 8-tap upsample, edge midpoints x1 plus diagonals x2, /12). Then the glass shader (`glass.frag`) rolls off the backdrop's luminance (chrome glass only), tints, clips to a rounded rectangle and adds a highlight along the inside of the edge (full at the top of the window, 45% at the bottom). The window's own pixels go on top, so a translucent client shows the blurred desktop through itself. The finished scene is blitted into the output framebuffer, **before** captures are served and the trusted overlay is drawn: ordering is unchanged and a test re-checks overlay exclusion on a glass scene. Everything here is context B / headless work (`fx`); nothing touches the winit window's context A.
- **A shared downsampled prepass** (`src/fx/blur.rs`, decision 0010 section 3). The scene is downsampled once, full to half to quarter; **window glass** chains from the half (`blur_passes` down and up, `blur_radius` the tap offset), **chrome glass** from the quarter. A glass surface re-runs the prepass only when something drawn since it ran lies within the blur's reach of that surface's rectangle (reach = `2.2 * r * 2^passes * 2^level` + slack, `blur::support`), so surfaces that do not touch each other share one prepass, while glass over glass and the dock over a window still see what is under them. `[glass] share_prepass = false` re-runs it for every surface and gives identical pixels (a test checks both). Sigma is `0.75 * r * 2^passes * 2^level` full-resolution pixels (level 1 window, 2 chrome), times the output scale.
- **Two materials.** *Window glass* (`[glass]` and `[glass.tint]`) sits under client windows and has no compositor text on it. *Chrome glass* (`[glass.chrome]`) sits under the dock, the desktop menu, the settings panel and the switcher's backdrop; it has a dark tint and an **enforced luminance ceiling**: the backdrop's luminance Y is rolled off in linear light before tinting, `b *= 1 / (1 + Y / luminance_max)`, so the glass is never brighter than `luminance_max * (1 - strength) + Y_tint * strength` and the dock's text keeps a contrast floor (5.9:1 against Oklab L 0.97 text with the shipped values) over any backdrop, including white. `tests/visual.rs` sweeps white, black, mid grey, a 2-pixel checker and a black|white split and asserts the measured label contrast clears 4.5:1 in each; a control run with the ceiling off must fail it. The trusted overlay has no glass (a scrim over the scene) and is not under the ceiling.
- **Linear light, deliberately split.** Blur, tint, ceiling and edge highlight run in LINEAR light: the chain's targets hold `sqrt(linear)` (gamma 2.0) in `Abgr2101010`, the first downsample (`down0.frag`, the sixth `Fx::progs` slot) decodes the encoded scene with the exact IEC 61966-2-1 function, `glass.frag` encodes on output. **Client translucency stays in encoded space**, on purpose: client alpha is authored for it, and KWin tried linear and reverted. The output framebuffer, the scene texture and captures stay 8-bit encoded. `[glass] precision` = `"rgb10"` (needs `Capability::_10Bit`; on GLES 2 the chain falls back to 8-bit and **logs a warning**), `"fp16"`, or `"srgb8"` (the old encoded-space blur); `linear_blur = false` is the same A/B at any precision.
- **What it still approximates.** Every window gets glass under its geometry; there is no per-window opt-out, and glass is only visible under a translucent client. The glass layer is not dithered, so very smooth glass can band by a code. Chain textures are clamped to the edge: Smithay's `create_buffer` leaves GL's default REPEAT, which made a blur tap off the bottom of the screen read the top (found because the dock, at the bottom, differed by a code between the shared and unshared prepass when a window sat at the top). Per-pass cost is a fixed ~65 us (`bind`, one quad, `finish`, a fence wait), measured the same at 1856x1160 and at 320x200, so the prepass cut the bytes moved 2.6-3.6x but the effects pass only ~22% at 8 non-touching surfaces (p50 4.27 to 3.32 ms, 1856x1160 at 1.45), and not at all when surfaces overlap each other (each re-runs the prepass). Cost still grows with surface count; the lever is pass count, not size (decision 0010 items 8-10).
- **Theme file and hot reload.** `--theme DIR` (default: `../contracts/theme` of this source tree, else built-in copies). The files are polled every 250 ms; on a change the theme is re-parsed and the shaders recompiled. A theme that does not parse, or a shader that fails to compile, is logged (`theme: ... keeping last good`) and the previous one stays in force; a shader that has never compiled falls back to the built-in copy. Not done: a frame-time watchdog (a shader that compiles but is too slow is not caught), and a shader that compiles but fails at draw time only drops that frame to the flat renderer.
- **Switcher.** Alt+Tab opens it (Tab / Shift+Tab / arrows move the selection, Return or releasing Alt commits, Escape cancels). Keys are filtered in `keyboard_input` (`src/fx/switcher.rs`): while open, no key reaches the client; Alt's own press and release are forwarded (so the client never sees a stuck Alt) and the release commits. Modifiers do work headless: `--test-input` takes `down alt`, `key Tab`, `up alt`. Each card is the window's live texture, re-rendered every frame into its own texture, drawn by `card.frag`, which inverts a perspective projection per pixel, so one shader draws both layouts: `grid` (flat cards, scaled to fit) and `flip` (a receding, rotated stack, `flip_angle_deg`). The layout is a theme key, so it hot-reloads while the switcher is open. The backdrop is the blurred, dimmed desktop. The selected card has an accent border.
- **Switcher limits.** A card is the window's surfaces only: a translucent window's card shows no glass behind it. No titles or icons on cards (no font path for client text, deliberately). No animation between layouts. Clicking cards does nothing (pointer events are not routed to the switcher). Popups are not on cards. A raised overlay closes the switcher.
- **Test affordance added:** `--test-input` also takes `move N X Y` (place the Nth window in stacking order), to build overlapping scenes.
- **Tests** (`tests/glass.rs`, run with the others): glass on/off frames differ; the blur turns a black/white step into a gradient with 29 intermediate pixels in an 80-pixel row, largest neighbour jump 8, the step midpoint at code 182 (134 when the same scene is blurred as encoded values, `linear_blur = false`; the glass-off control is a one-pixel step), 10-90% luminance width 30.5 px against the 30.4 the theme's identity predicts; `tests/visual.rs` adds the dock-label contrast sweep, the prepass-sharing equivalence tests and the chrome blur width (60.2 px against 60.8); a hot reload changes the frame, also for the pass count; a deliberately broken shader and a broken theme file are rejected, the frame is identical to the last good one and the compositor keeps serving captures; a valid edit afterwards is picked up; the switcher shows N cards for N windows (2, 3, 4) and the flip layout is perspective-slanted; the trusted overlay is still absent from captures of a glass scene. `tests/evidence.rs` regenerates `demos/phase-1/` when `AURORA_EVIDENCE_DIR` is set.

## Shell chrome: text, background, dock, input config

Code: `src/text.rs`, `src/shell/`, `src/fx/background.frag`. Drawn by the compositor itself, no UI toolkit, through the same offscreen scene and context B as windows. **It is ordinary chrome: it is in captures.** The trusted overlay is still drawn after captures are served and stays out of them (`tests/shell.rs` re-checks this with the dock up).

- **Text** (`text.rs`): cosmic-text (fontdb discovery, shaping, fallback, swash). API in logical units: `metrics` (ascent/descent/leading), `string_width`, `escapements` (per char), `draw`. Glyphs are rasterised at `size * scale` device pixels and cached per (face, size, sub-pixel bin) by swash. The 8x16 bitmap font remains as the fallback when no font exists (`TextSystem::description` says which ran) and for the trusted overlay.
- **HiDPI**: winit passes the host factor (1.45 here); headless takes `--scale F`. See "HiDPI" below for the logical/physical boundary, what clients are told, and what is not done.
- **Background** (`[background]` in the theme file): `mode = "shader" | "image" | "gradient" | "solid" | "video"`. `image` is scaled to cover and centred (crop), re-read when the file changes, and falls back to the gradient if unreadable. `video` can be selected from Desktop Settings: **Choose video…** browses folders under HOME (starting in Downloads when present), skips symlinks, and lists common video formats. Selecting a file writes the canonical path and enables video mode. Playback requires ffmpeg and ffprobe; the theme's `video_speed` setting controls playback speed. `shader` is the `background` shader slot (`time`, `res`, `top`, `bottom`, `accent`), hot-reloaded like the others; the built-in default is `src/fx/background.frag` (copy it to `<theme>/shaders/background.frag` to edit it). `speed` scales shader time, `--freeze-time` pins it to 0.
- **Desktop** (`[desktop]`): clock, date and hostname, top right of the usable area.
- **Dock** (`[dock]`): glass panel on `edge`, items from `registry.apps@v1` over the bus (`--bus-socket`, refreshed every 5 s off the main thread). It reserves its strip: new windows start in the usable area and maximise to it. Hover highlights; a click opens a compositor-drawn verb menu for that app (one row per verb: name, manifest summary, effect class; `registry.verbs@v1`, same off-thread ask); choosing a verb runs `aurora open --pick --app ID --verb NAME` (`--aurora PATH`), in a terminal when `terminal` finds one, so only the file grant is left to the terminal powerbox (decision 0011 proposes drawing that too). Not handled: fullscreen (ignored), re-fitting windows when the dock changes, dragging windows under the dock (allowed; the dock draws over them).
- **Input** (`[input]`): rules/model/layout/variant/options, repeat rate/delay; hot-reloaded onto the live seat. `menu_scroll_acceleration` defaults to `true`; it speeds up rapid mouse-wheel bursts in long Deskbar menus while leaving touchpad scrolling precise. Toggle it in Settings → Scrolling → Wheel acceleration. A keymap xkb rejects is logged and the old one stays.
- **Frame stats** (`--frame-stats PATH`, `src/stats.rs`). Writes one CSV row per rendered frame (`frame,total_ms,effects_ms,scene_ms,prepass_ms,chain_ms,composite_ms,switcher_ms,blit_ms,overlay_ms,surfaces,prepasses,fx`), unbuffered, so a killed compositor loses nothing. It exists because frame time is a budget with a VARIANCE term (a deadline-driven compositor that misses unpredictably starts compositing early, which costs input latency on every frame): the summary is p50/p95/p99/max plus standard deviation, by nearest rank; `--test-input` answers `stats [N]` with it over the last N frames, and it is logged every 300 frames. While it is on, the effects pass blocks the CPU on a fence at the end of each phase (the compositor otherwise waits on the GPU side only, so wall clock would time command submission, not the GPU), so a stats run is slightly slower than a normal one. No GPU timer queries.
- **Flags**: `--xwayland` (start Xwayland and export `DISPLAY`; see "XWayland" below; off by default, so nothing spawns an X server unless asked).
- Test flags: `--legacy-scene` (flat 25,25,25, no clock; the old tests use it), `--freeze-time`, `--scale F`, and `--test-input` now also takes `pointer X Y`, `click`, `keysym NAME`, `frame N` (the reply is held until N more frames have rendered: deterministic stepping) and `stats [N]`.
- Winit's direct fallback (no second EGL context) draws none of this.

## Desktop menu and settings panel

Right-click on the bare desktop (no window, not the dock) opens a glass menu; its **Settings...** item opens a settings panel. Both are compositor chrome like the dock, for the same reason: system UI a client must not be able to impersonate. They are drawn into the scene, so they ARE in captures; only the trusted approval overlay is not (it is drawn after captures are served, and nothing here goes through that path).

- `src/shell/menu.rs` is the primitive: entries (item, header, separator; items can be disabled, checked, annotated), logical-unit layout measured with `text.rs`, pointer hit-test, keyboard (Up/Down skip non-items, Return, Escape). A choice yields an `Action`; `Aurora::run_action` runs it.
- `src/shell/settings.rs` builds the panel from the live theme (rows carry the theme edits a click makes), so it never holds a second copy of a setting. Pages: Display (output scale; resolution, refresh rate and monitors shown as unavailable with the reason: host-owned while nested, real on DRM/KMS), Desktop (background mode, video file chooser and speed, Oklab top/bottom/accent), Dock & Text (edge, enabled, size, font family, size), Keyboard (xkb layout/variant, repeat rate/delay).
- Persistence: `Fx::apply_edits` edits the theme file with `toml_edit` (comments and order kept), refuses anything `Theme::parse` or xkb would reject (a layout/variant xkb cannot compile is never written), writes atomically and forces the next hot-reload poll. With no theme directory the edit applies to the session only and the panel says so. The output scale is a new `[output] scale` key (0 = follow the host); `Aurora::sync_scale` applies it over the host's value.
- Motion: cubic ease-out, `1 - (1 - t)^3`, 140 ms for the menu and 180 ms for the panel. Content fades in and the panel grows from 94% to 100% of its size, anchored at the corner nearest the pointer (menu) or the centre (panel); the glass behind it fades by scaling its tint and edge strength. No exit animation.
- Test affordances: `--test-input` gains `rclick`. Layout is logged (`menu: layout`, `settings: layout`) in device pixels so tests can compare decoded captures with where `text.rs` put the text; `tests/chrome.rs` does, at scale 1 and 1.45.

## Window decorations

Code: `src/shell/deco.rs` (layout, hit-testing, drawing), `src/windeco.rs` (the glue to the `Space`, the seat and the grabs), `src/handlers/decoration.rs` (`xdg_decoration_manager_v1`). Tests: `tests/decoration.rs`, and the title-contrast sweep in `tests/visual.rs`.

- **Who is decorated.** A toplevel whose decoration mode is not client-side: server-side is the default (a client that never binds the manager, which is every Haiku window, is decorated), and a client that asks for client-side is told so and left bare. A managed X11 window is decorated unless it asked for no decorations (Motif hints); an override-redirect X11 window (menu, tooltip) never is. A fullscreen window is not.
- **The bar** hangs *above* the client: the client's geometry is unchanged, so the move and resize grabs (`grabs/`, the same ones `xdg_toplevel.move`/`resize` start) work in client geometry as before. Chrome glass (the dock's material, with its luminance ceiling) is under it, so the title keeps a 4.5:1 floor over any backdrop; `tests/visual.rs` sweeps six backdrops for a focused and an unfocused title and has a control with the ceiling off that must fail. The close button sends `xdg_toplevel.close` (or `WM_DELETE_WINDOW`): a request a client may refuse. A press is a close only if the release is still on the button.
- **Style.** `[decoration] style = "bar"` (default: a bar the width of the window) or `"tab"` (BeOS's tab: the same chrome, only as wide as the title, hung from the window's top-left). Heights, hit tolerances and colours (Oklab tokens) are in the same table, in logical pixels.
- **Focus** is not shown by colour alone: the focused bar has a yellow stripe along its lower edge, a bold title (so it is wider: `tests/decoration.rs` asserts it) and a filled close button; an unfocused one has a hairline, a regular title and a bare glyph. Focus and close-button hover ease out over `ease_ms` (140), on the same cubic as the menus.
- **Hit-testing** is in logical units: `grip` (8) is how far OUTSIDE the frame a press grabs an edge, `corner` (20) how far along the edge a corner reaches, so the target is 8 device pixels at scale 1 and 11.6 at 1.45. Nothing is taken from the client's own pixels. A window whose client pinned its size (min == max, which is what `B_NOT_RESIZABLE` becomes), a maximised window and a fullscreen one have no edges. min/max size hints are the resize grab's own. The topmost window a press touches wins, and so does the client's own pixels over a lower window's grip.
- **Double-click** the bar (within `double_click_ms`, 400, and 8 logical pixels) maximises into `usable()` less the bar, and again restores the exact old place and size.
- **Placement.** The first commit with a buffer places a toplevel (its size is not known earlier): a dialog (`xdg_toplevel.set_parent`, or X11 `WM_TRANSIENT_FOR`; the Haiku app server sets the parent of every `B_MODAL_*_WINDOW_FEEL` window, which is what a `BAlert` is) is centred on its parent, anything else cascades from `usable()`'s corner in 32 px steps and wraps. Everything is kept inside `usable()` with its bar. A placement `persist.rs` restored wins. A dragged window cannot leave its bar above the usable area.
- **`--legacy-scene`** is the pre-shell look and keeps its old behaviour: no bars, new windows at the origin. The tests that compare frames byte for byte rely on it.
- **Not done:** resize and move cursors (the compositor draws no cursor image; the host's is shown), a maximise button, snapping to screen edges, minimise.

## HiDPI

Code: `src/scale.rs` (the boundary), `src/fx/` (window and card drawing), `src/trusted/draw.rs` (overlay), `tests/hidpi.rs`.

- **The boundary.** The output carries one fractional scale (`Output::current_scale`, snapped to 1/120). The `Space`, windows, xdg configures, popups, pointer coordinates and `--test-input pointer X Y` are LOGICAL (`smithay::utils::Logical`). The output mode, the scene texture, captures, glyph rasters, GL calls and the dock layout (`shell::layout`, pure device-pixel functions) are PHYSICAL. Conversions happen in a handful of named places and nowhere else: `fx::window_elements` / `render_scene` (window location and size, glass rectangle, glass radius/blur/edge width times the scale), `fx::switcher::draw` (a card is the window at device size), `input.rs` (pointer to dock hit-test; dock strip to usable area, rounded inwards), and the overlay.
- **What clients are told.** `wl_output.scale` and `wl_surface.preferred_buffer_scale` carry the integer ceiling (1.45 says 2); `wp_fractional_scale_v1` carries the exact value (174/120); `wp_viewporter` is advertised, and Smithay's surface elements honour the viewport destination and buffer scale. A scale-1 client (testclient's default) is therefore LOGICAL-sized: 420x300 covers 840x600 device pixels at scale 2 (upscaled, bar interiors exact). An integer-scale client draws at 2x and is scaled down to 1.45 (sharp). A fractional client draws `round(logical * scale)` and sets `wp_viewport` to the logical size; at 1.45 a 420x300 client is a 609x435 buffer mapped 1:1, pixel exact.
- **Overlay.** The trusted overlay is laid out in logical units and rasterised by `text.rs` (cosmic-text) at device size: one text stack. Capture exclusion is unchanged (it is by draw order, see above). The 8x16 bitmap font is still the fallback when no font exists.
- **Test clients.** `examples/testclient.rs`: `--size` is logical; `--hidpi` (fractional scale + viewport, else integer), `--integer-scale`; it prints `output_scale`, `fractional_scale`, `buffer ... logical ...`, and `pointer_enter/motion` in surface-local (logical) coordinates.
- **Not done.** Switcher cards are not clickable (as before). `wp_viewport` source cropping is Smithay's, untested here. Output scale changes while windows are mapped re-announce to surfaces but windows are not re-fitted. No per-surface scale (single output). Text in the switcher is still absent (as before).

## XWayland

Code: `src/xwayland.rs`, `tests/xwayland.rs`, `examples/xclient.rs`. `--xwayland` starts Smithay's `XWayland` and an `X11Wm` at launch (eager; no lazy mode). `DISPLAY=:N` is exported in the compositor's environment as soon as the sockets are bound (children inherit it, a client started at once waits for Xwayland) and printed as `aurora-compositor: xwayland DISPLAY=:N`; `xwayland ready DISPLAY=:N` follows when the window manager is attached. If Xwayland dies Aurora starts another on the same number (3 starts that never get Ready and it gives up).

Deskbar-launched host applications are explicitly routed to the nested session: they inherit Aurora's `WAYLAND_DISPLAY` and `XDG_SESSION_TYPE=wayland`; with XWayland enabled they use Aurora's `DISPLAY`, and without it the outer desktop's `DISPLAY` plus inherited GTK/Qt/SDL/EGL backend overrides are removed so the toolkits can select Wayland.

- **Same `Space`.** An X11 window is a `Window::new_x11_window` in the same `Space` as the Wayland ones, so the dock, switcher, captures, glass and the trusted overlay need no change. A managed window is mapped at the usable-area origin (never under the dock) and takes the keyboard once xwayland-shell has given it a `wl_surface`; clients cannot move themselves, they can resize. An override-redirect window (menu, tooltip) is mapped exactly where it asked and never takes the keyboard. Maximise requests fill the usable area; move requests start the normal move grab.
- **Scale: 1.** Xwayland is given client scale 1, so an X window of N x M pixels is N x M LOGICAL units and covers N*s x M*s device pixels at output scale s (`tests/xwayland.rs` checks 1 and 2: xmessage's 300x120 is 300x120 and 600x240 pixels). X11 has no fractional scale, so `scale::announce` skips X11 surfaces and X geometry never enters `Physical`. At scale 2 an X app is the same size as at 1 but soft (a 1x buffer upscaled); the sharp alternative (client scale = output scale) makes X apps tiny and gives the `Space` two units.
- **Not done.** Clipboard/selection between X11 and Wayland, X11 resize requests, fullscreen, window titles on the dock/switcher (as for Wayland windows), cursor image for X windows. Tests skip, saying so, when `Xwayland` is not installed.

## Clipboard and primary selection

Code: `src/clipboard/` (design in the module docs of `mod.rs`; loop prevention in `slot.rs`; the host connection in `host.rs`), `tests/clipboard.rs`, `examples/clipclient.rs`. Aurora serves `wl_data_device`, `zwp_primary_selection_device_manager_v1` and `ext_data_control_manager_v1`, so guest-to-guest copy, middle-click paste and clipboard managers work inside Aurora, and (by default, when it has a host window) copy and paste are bridged to the host in both directions, clipboard and primary.

- **Protocol.** The bridge is a second, independent `wayland-client` connection to the host (winit's is not available for binding protocols), driven from calloop. It uses the host's `ext_data_control_manager_v1`, not `wl_data_device`: `set_selection` there needs a serial from a real input event and keyboard focus, which a side connection never has. There is no wl_data_device / wlr fallback: it could not work without focus. A host without `ext_data_control` gets no bridge.
- **Lazy, zero-copy.** A host selection becomes a compositor-side selection with the same MIME types and no data. On paste, the guest's pipe is passed to `ext_data_control_offer_v1.receive` on the host offer, which stays valid until the host's next `selection` event (at which point the guest's selection is replaced too). Guest to host is the mirror: the host's `send` fd goes to the guest's source. Aurora never reads, buffers or blocks on clipboard bytes, whatever their size. A guest copy lives as long as Aurora (like `wl-copy`, it dies with its owner).
- **Loops.** Per target, a state machine records who originated the selection in effect. Host-origin selections never re-enter via `new_selection`; the host's echo of our own source is recognised (live source, same type set) and swallowed, with the offer held in case it was a same-typed foreign copy (then adopted when our source is cancelled); a guest clearing the selection clears the host's only if the guest owned it; and a circuit breaker (more than 12 bridged changes in 2 s) stops bridging that selection for 10 s, for two clipboard managers fighting across the bridge.
- **Flags.** On by default with a winit host. `--no-host-clipboard` disables it. `--host-clipboard-display PATH|NAME` bridges to a specific host socket instead of `WAYLAND_DISPLAY` (a test affordance: the tests use a second headless Aurora as the host). Headless and `--drm` have no host and log that bridging is off; so does a host without `ext_data_control`, an unreachable or silent host (the handshake is bounded to 3 s), or a connection that later dies. Startup never fails because of it.
- **Privacy.** `ext_data_control` lets any client of the user read the selection without focus (`|_| true` in `state.rs`, like the input method). Inside Aurora, an app can therefore see what the user copies.
- **Tests never touch the real host clipboard.** `cargo test --test clipboard` runs two headless compositors; `slot.rs` has unit tests for MIME negotiation and the state machine. `wl_data_device` / `zwp_primary_selection` guest clients are not driven by a test (they need keyboard focus); all three share the code path that bridges.
- **Manual host round trip (run it yourself, on purpose: it overwrites your real clipboard).** In a host terminal start Aurora with a window (`aurora-up`, or `aurora-compositor`), then:
  1. Host to Aurora: `printf 'from host' | wl-copy`, then in a terminal inside Aurora `wl-paste` prints `from host`. Select text in Firefox on the host, then `wl-paste --primary` inside Aurora (or middle-click in an Aurora client) gets it.
  2. Aurora to host: inside Aurora `printf 'from aurora' | wl-copy`, then on the host `wl-paste` (or Ctrl+V in Firefox) gives `from aurora`. Same with `wl-copy --primary` and middle-click.
  3. The startup log says `host clipboard bridging is on`, or why it is off.

## Drag and drop

Code: `src/dnd/` (design and the winit investigation in the module docs of `mod.rs`; the host `wl_data_device` and our own `wl_pointer` on the host connection in `host.rs`; guest-to-host in `out.rs`; the file policy in `policy.rs`; `standin.rs` is the test stand-in for winit's window), `tests/dnd.rs`, `examples/dndclient.rs`, `demos/drag-drop/run.sh`, decision `contracts/decisions/0020-drag-and-drop.md`.

- **Host to Aurora: works.** Dragging text, HTML, an image or a file from a host application over an Aurora window is a normal `wl_data_device` drag for the client under the pointer. The offer's MIME types and actions are carried through; data is streamed lazily and never passes through Aurora (the guest's pipe goes to `wl_data_offer.receive` on the host). Leaving without dropping cancels the drag on both sides and leaves no button stuck.
- **Aurora to host: works, by hand-off at the window edge.** A drag started by an Aurora client is an ordinary Smithay drag between guest windows until the host's pointer leaves Aurora's window with the button still down; at that moment the bridge calls `wl_data_device.start_drag` on the host with a source offering the same MIME types, and the host owns the drag from there. `start_drag` needs two things winit does not hand out: the origin surface (winit's window, wrapped as a proxy on our queue with `ObjectId::from_ptr`; `state.host_surface`) and the serial of the press that is still held, which our own `wl_pointer` on the host connection hears -- the same `wl_pointer` whose position decides the hand-off. Smithay's grab is then unset without cancelling the guest's source (`dnd::out::Wrapped` swallows exactly that one call), and the host's `wl_data_source` events drive the guest source from then on: `target`, `send`, `action`, `dnd_drop_performed`, `dnd_finished`, `cancelled`, one for one. Data is never copied through Aurora: the host target's pipe is handed to the guest app. The drag is NOT handed over while the pointer is inside the window, so guest-to-guest drags never round-trip through the host.
- **Drag feedback.** A translucent card with a page on it (`dnd::out::icon`) is passed to `start_drag`, so the host draws something under the cursor for a drag out of Aurora; what the host draws over its own windows is the host's. In both directions the app that is dragging now gets `wl_data_source.target` when the thing under the pointer accepts, and `None` when it does not: Smithay leaves `Source::accepted` as a no-op for a `wl_data_source`, so before this nothing ever sent it and a dragging app -- guest-to-guest included -- was never told whether its drag would be taken. **Aurora still does not draw a drag icon for its own clients' drags** (the icon surface `start_drag` carries is accepted and given the role, then ignored by the renderer); a drag between two Aurora windows shows the app's own hover feedback and nothing under the cursor.
- **Files out of a domain: withheld.** A client in a domain sees in-domain paths (`/run/aurora/drops/...`), which name nothing on the host, so a confined source's `text/uri-list` and relatives (and the `text/plain` twin) are not offered to the host; everything else is. A drag with nothing left is not handed over at all and says so in the log. An unconfined client's paths are real host paths and go out unchanged.
- **Files into a domain: a grant, or nothing.** A dragged file is `text/uri-list`, a host path, which means nothing inside a domain, so a client not provably outside one (the clipboard's fail-closed test) is never shown a host path. What it gets instead depends on whether the drop can be a grant (decision 0020, `grant.rs`): with a domain the kernel named and a controller to ask (`--drop-socket`), the drop IS the gesture -- at the host's `drop` Aurora reads the list once into a bounded buffer, resolves symlinks, refuses anything that is not a regular file or a readable directory, and asks the controller to mount exactly those into that domain read-only; the app is answered with a list naming the in-domain paths, and only if it accepted the list in the first place. Without a domain or without a controller, `text/uri-list` and relatives (and the `text/plain` twin that file managers fill with the same path) are withheld, the log says `withholding [...] from a confined client`, and a pure file drag shows the app no drag at all. **What authorises the app to open the file is the mount the controller made for that drop, not the string in the list** -- a refused or squatted reply (any guest path outside `/run/aurora/drops/`, or a path nobody dropped) is refused whole and the app gets an empty list.
- **How it listens.** winit 0.31 implements Wayland drag and drop but Smithay's winit backend discards those events, and a second connection (the clipboard's trick) owns no surface to be dragged over. So the bridge binds its own `wl_data_device` on a second event queue of winit's own connection (`Backend::from_foreign_display`). Needs a Wayland host; on X11 the log says the bridge is off. winit's own device rejects every drag on enter and Aurora cannot reach it, so ours repeats its accept on every motion. **That part is verified only against Aurora-as-host, not against KWin, Mutter or wlroots.**
- **Flags.** On by default with a winit host. `--no-host-dnd` turns it off. `--host-dnd-display NAME` opens a stand-in window on that host socket and listens there (test affordance; the tests use a second headless Aurora as the host). `--deny-cgroup PATH` also makes clients at or below that cgroup count as confined here and for the clipboard.
- **Tests never touch the real host's drag state.** `cargo test --release --test dnd` runs two headless compositors: a host Aurora, and the compositor under test with `--host-dnd-display`. A `dndclient source` on the host starts a real drag, the host's injected pointer carries it over the stand-in window, a `dndclient target` in the compositor under test receives it. They check the types and positions that arrive, data intact (including 3 MiB), leave-without-drop cancelling cleanly (and a second drag working after), a target that accepts nothing, a confined client being shown no path (and the control without the deny), and the bridge saying why it is off. The other direction is the same rig reversed -- the source inside Aurora, the target on the host -- and checks the types and the bytes that come out in the host's app, that the host's refusal reaches the guest app as `target none` then `cancelled`, that a domain client's paths are withheld, that a drag between two guest windows is never handed over even while the host pointer moves with it, and that a drag out still works after something was dropped in.
- **The demo.** `demos/drag-drop/run.sh` drives both directions and the rich clipboard over a real stack and reads the bytes out of the far end; `--manual` does the same two drags on your own session, with your hand on the mouse, and asserts afterwards. One physical click is injected on both compositors, because two headless compositors share no input device.
- **Manual host round trip (run it yourself, on purpose; it uses your real desktop's drag and drop and I have not run it). `demos/drag-drop/run.sh --manual` sets this up and asserts on it; the steps below are the same thing by hand.** Start Aurora with a window (`aurora-up` or `aurora-compositor`) and open a graphical client in it that accepts drops (a text editor, or `dndclient target` from `examples/`). The startup log should say `host drag and drop bridging is on`.
  1. Files: drag a file from the host file manager onto the Aurora client. A client outside a domain gets `file:///...` and can open it. The log says `a host drag entered Aurora's window offering [...]`.
  2. Text: select text in a host browser and drag it onto the client.
  3. Cancel: start a drag, move over the Aurora window and press Escape, or move back out and release. The client sees `leave`; nothing is dropped; the next drag works.
  4. A domain app (anything launched through a domain): drag a file onto it. It must see no drag, and the log must say `withholding [text/uri-list ...] from a confined client`.
  5. Out of Aurora: press on a client inside Aurora, drag out of the Aurora window, drop on a host app that takes text. The log says `a guest drag left Aurora's window; the host now has it, offering [...]`. If it says the surface is not known, `state.host_surface` was not set (see `src/winit.rs`), and the bridge will have said `host to guest only` at startup.
  6. The thing that may differ by host: if step 1 shows the cursor as "not allowed" over Aurora, the host resolved winit's rejection over ours. Start with `--no-host-dnd` to confirm that is the cause, and report the host compositor.

## Text input and input method

Code: `src/handlers/mod.rs`, `tests/ime.rs`, `examples/imeclient.rs`, `examples/testclient.rs --text-input`. The compositor advertises `zwp_text_input_manager_v3` and `zwp_input_method_manager_v2` and uses Smithay's implementations: text-input focus follows keyboard focus (focus enter/leave on the focused surface's text input, the input method is activated and deactivated with it). A text input is only entered while an input method is bound (so a field gets no `enter` before one exists); one that binds afterwards activates for the already focused field. Preedit, commit and delete-surrounding from the input method reach the client between `done` events. **The compositor draws nothing for the preedit**: the text-input client draws its own preedit; an input method's candidate window is an `input_popup_surface` that Smithay positions by the cursor rectangle and renders with its parent window. Any client of the user may bind the input method (`|_client| true` in `state.rs`); it sees keys while it holds a keyboard grab, the same trust as a virtual keyboard. Not done: keyboard grabs are not exercised by a test, and the popup surface is placed by Smithay but not checked in pixels.

## Trusted path

Decision 0003 reserved "a surface class only the compositor can draw". This is its first implementation: approval prompts for destructive and external verbs, requested by the controller (`controller/README.md`, "Approval"). Code: `src/trusted/`.

**Design.**
- The overlay is not a surface. There is no Wayland object for it: `ext_image_copy_capture` and every other global are unchanged, and `tests/trusted.rs` lists the advertised globals and checks none concerns it. It is a record in `Trusted::queue`, rasterised by the compositor itself (`draw.rs`: the shared cosmic-text stack in `text.rs` at the output scale, with the built-in 8x16 bitmap font from `tools/gen_font.py` as fallback; a CPU canvas, one texture and a dimming scrim), and drawn **after** every client surface in `render_and_capture`.
- **Capture exclusion is by order, not by filter.** `render_and_capture` renders the space, serves queued capture frames from the framebuffer (`serve_pending`), and only then draws the overlay. A capture therefore reads a framebuffer that never contained it. Any new capture or screencast path must read at that same point; one that reads after `draw_overlay` would leak it.
- **Input.** While any overlay is queued: keyboard focus is taken from the client (it receives `wl_keyboard.leave`, so it sees no further keys and no stuck keys), every key goes to `Aurora::keyboard_input` and is intercepted for the overlay (`a` allows; `d` or Escape denies; anything else is swallowed), pointer events are dropped, and a window that maps meanwhile is not given focus. Releases of keys pressed during the overlay are swallowed after it goes away too. When the last overlay is decided or withdrawn, the previous focus is restored if that surface is alive.
- Several requests queue; the first is shown, the count is displayed. An undecided request is denied at its deadline (`timeout_ms`, default 60 s, clamped 1 s to 10 min). If the requester hangs up, its overlay is withdrawn.
- Displayed text is untrusted (app names, paths and args come from apps). It is reduced to printable ASCII (everything else becomes `?`), each field is limited to 2048 characters, grants beyond four are replaced by a visible "+N more" line, paths keep their tail, args wrap to three lines. Text cannot add layout, but it can still say misleading words inside its own field.

**The request channel.** A Unix socket, not the Wayland socket: `--trusted-socket PATH` (default `$XDG_RUNTIME_DIR/aurora-trusted.sock`), mode 0600. One JSON line in, one out:

    {"v":1,"op":"approve","request_id":"..","app":"..","domain":"<name>","domain_identity":"domain:<name>:<hex>","verb":"..","effect":"destructive",
     "grants":[{"path":"..","mode":"rw","source":"gesture"}],"args":{...},"timeout_ms":60000}
    {"v":1,"request_id":"..","decision":"allow"|"deny","key":"a","reason":"key"|"timeout",
     "domain_verified":"true"|"false"|"unknown","domain_verify_detail":"..","domain_source":"bus"|"claim","domain_identity":"..",
     "domain_mismatch":"true"|"false","sig":"<hex HMAC-SHA256>"}   or   {"v":1,"error":".."}

The decision comes only from the keyboard, never from the socket: nothing on the socket can answer a prompt, including the requester. The reply goes only to the connection that asked.

**What the socket authenticates.** On accept, before reading any byte, `SO_PEERCRED` gives the peer's uid and pid, and `/proc/<pid>/cgroup` its cgroup. A peer is refused unless its euid is allowlisted (default: the compositor's own; `--trusted-uid N`, repeatable, replaces it) **and** no component of its cgroup path is `aurora-domains` (the parent of every domain cgroup the adapter creates; the same `0::` cgroup-v2 reading the bus uses for attestation) and it is not at or below a `--deny-cgroup PATH`. Unreadable or non-v2 cgroup information refuses (fail closed). Tests: another uid is refused; a peer inside a denied cgroup (this test process's own, passed as `--deny-cgroup`) is refused; neither produces an overlay.

**Signed replies** (`src/trusted/sign.rs`). Every decision reply carries `sig`, an HMAC-SHA256 over the request id, decision, key pressed, reason, `domain_verified`, `domain_verify_detail`, `domain_source`, `domain_identity` and `domain_mismatch` (each field length-prefixed, after the label `aurora-approval-reply-v1`). The key is a 32-byte file shared with the controller: `$AURORA_APPROVAL_KEY`, else `$XDG_RUNTIME_DIR/aurora/approval.key`, created atomically with mode 0600 by whichever of the compositor and the controller starts first, and refused on load unless it is a regular file owned by this user with mode 0600 and 32 bytes (the same scheme as the powerbox ticket, `controller/ticket/key.go`, but a different file). If the key cannot be loaded the compositor says so on start and replies unsigned, which the controller refuses. The controller verifies `sig` and that the signed request id is the one it sent (`controller/README.md`, "Signed replies"). `{"error":..}` replies are not signed: they never allow. SHA-256 and HMAC are implemented in `sign.rs` because the lockfile has no hash crate and nothing could be installed; they are checked against the published SHA-256 and RFC 4231 HMAC vectors.
- **What this buys:** a reply the controller accepts was produced by something that held the key file. A process that binds the socket path first and never read the key cannot produce one; neither can a replay of an earlier reply for another request, nor an edit of any signed field.
- **What it does not buy:** any process that can READ the key file (every same-uid process, by default) can sign. This is key possession, as with the powerbox, not kernel authentication of the compositor. The signature does not cover the request text (app, verb, grants, args), only the decision and the domain shown.
- Tests (`tests/signed.rs`): the reply is signed and the MAC recomputed independently from the key file matches; a timeout deny is signed too; changing any one signed field changes the MAC; a loose-mode key file is refused at start and the reply is then unsigned.

**Domain verification** (`src/trusted/verify.rs`). The request carries the domain's display name and the bus identity the controller claims for it. Before drawing, the compositor asks busd itself: it connects to the bus session socket (`--bus-socket PATH`, default `$AURORA_BUS_SOCK`), sends `bus.inspect@v1` and looks the identity up in `domains`. The check runs on a thread with a 1.5 s deadline, so a slow or hung busd never stalls the compositor loop, and the prompt is drawn when it returns, never refused.
- `domain_verified:"true"` (drawn as a cyan `VERIFIED` line): busd has a domain registered under exactly that identity, the identity's name part equals the displayed name, and busd holds a cgroup for it (the thing it attests connections against; without one the domain is registered but unattestable, which is `false`). The live connection count is shown for information and is **not** required: a domain with no connection open at that moment still verifies.
- `"false"` (yellow banner `UNVERIFIED DOMAIN`, the name drawn as `CLAIMED "<name>" (NOT VERIFIED)`, busd's reason below it): busd answered and does not vouch for the identity (unknown, no cgroup, name and identity disagree, no identity sent).
- `"unknown"` (same banner, "busd could not be asked"): no bus socket configured, busd unreachable, a bad reply, or the deadline passed. Never `true`.
- **The ceiling.** `true` proves exactly this: a domain with that identity exists in busd and busd attests it. It does **not** prove the request came from that domain, nor that this invoke will run in it. Only the controller knows which domain an invoke runs in, and the compositor takes the controller's word for that association; the controller is just an allowlisted same-uid peer (below). A same-uid process can name a real, attested domain and get `VERIFIED`. What the check does close: inventing a domain, or a name and identity busd has never registered, now shows as an unverified claim.
- Workaround: busd has no narrower read verb, so the compositor fetches the whole `bus.inspect@v1` listing (clients, services, handle ids, never tokens) and reads only `domains` and `clients[].domain`. Any session-socket peer can do the same, so this widens nothing.
**Bus-attested domain (`src/trusted/attest.rs`, decision 0003).** The controller runs `aurora-preflight` inside the app's domain before the prompt. The helper publishes `approval.preflight` (request id, app, verb, effect, grants) on the domain's own bus socket, so busd stamps `from` with the identity it derives from the accepting socket and the connector's cgroup. After the request arrives the compositor reads that event from the bus log (`bus.log@v1`, topic `approval.preflight`, last 2 min) by request id and displays the **bus's** domain, not the one in the request.
- An event counts only if: `from` is `domain:<name>:<id>` (session-socket senders are ignored), request id, app, verb, effect and grants equal the prompt request's (a recorded event cannot be replayed under another request), its timestamp is within 60 s, busd still has the domain registered with a cgroup, and the request id has not attested a prompt before (remembered, 4096 ids). Events for one id from two different domains are a conflict and attest nothing.
- Attested: the domain line is `BUS-ATTESTED` (green). If the controller claimed a different domain, the overlay gets a red `DOMAIN MISMATCH` banner, shows the bus's domain, and lists the controller's claim as `REJECTED`. The reply adds `domain_source:"bus"`, `domain_identity` (what was shown) and `domain_mismatch`.
- No usable event (helper missing, failed, slow, or a forger who never ran code in a domain): the old display, now with a purple `CONTROLLER'S CLAIM` line, `domain_source:"claim"`, and the reason in `domain_verify_detail`. The prompt is always shown; absence of an event never suppresses it and never upgrades it.
- Tests: `tests/attest.rs` (fake busd with `bus.inspect@v1` and `bus.log@v1`; reads the compositor's own frame): attested identity; bus overrules a controller naming another domain and flags it; same-uid claim with no event; one-time use and conflicting senders. Unit tests for event selection in `attest.rs`. Real busd and a real in-domain helper: `controller/demo-attested.sh`.
- **Ceiling.** The bus attests *where the helper ran*. A same-uid host process can run the helper inside any domain it can `domain run` (demo step 3 does exactly that) and so get any domain attested, with a request id and content it chooses; the setns attack in `bus/README.md` (8g) does the same. The verb and grants text is still the controller's, and the controller still chooses which domain the helper and the payload run in. What changed: a process that cannot run code in the domain it names can no longer get it displayed as bus-attested.
- The reply carries `domain_verified` and `domain_verify_detail` whether the human allows or denies; the controller records them in provenance.
- Tests (`tests/verify.rs`, a fake busd speaking the real `bus.inspect@v1` wire shape; `src/trusted/verify.rs` unit tests for the decision): verified, unknown-to-busd, name/identity mismatch, unreachable bus, hung bus. Each reads the compositor's own dumped frame (banner pixels present or absent) and the reply. The real busd is exercised by `controller/demo-verified.sh`.

**What it does not authenticate.**
- Any same-uid process outside a domain cgroup passes. It cannot approve anything, but it can put up a prompt with any text it likes (a misleading verb or app name), spam the queue so real prompts wait or time out, and learn nothing from the reply to someone else's request. The controller is not distinguished from other same-uid processes: no executable or unit check. A distinct uid for the controller plus `--trusted-uid` would close that; not done.
- The compositor does not know what the verb really is, and it can tell which domain asked only when the request came with an `approval.preflight` event busd stamped from inside that domain (see "Bus-attested domain"); otherwise the domain is the allowlisted peer's claim. Verb, grants and args are always the peer's text.
- The controller checks the compositor's uid, that it is outside a domain cgroup, and now that the reply is signed with the approval key (`controller/README.md`, "Approval"). A same-uid host process that binds the socket path first still passes the uid and cgroup checks and still receives the request text, but cannot answer `allow` unless it can read the key file; if it can (any same-uid process can, by default), it can. The signature covers the decision and the domain shown, not the verb, grants or args that were displayed.
- The cgroup check relies on a domain's processes being unable to leave its cgroup, and on domains not holding the socket path. Neither was tested here; an app confined only by a mount namespace never sees `$XDG_RUNTIME_DIR`, which is the first line of defence.
- A cooperating client learns a prompt exists: it receives `wl_keyboard.leave` when the overlay rises and `enter` when it falls. Not hiding that is the price of not leaving stuck keys.
- Look-alikes are not prevented. A client can draw its own window that looks like this prompt. The real one differs only in that it is above everything, swallows keys and the client's focus is lost; the user has no secret or secure-attention key to tell them apart, and nothing in the compositor stops a client mimicking the layout.
- Keys are matched by keysym of the active layout (`a`, `d`, Escape). Nothing shows that a human pressed it: key events come from the backend. Clients have no virtual-keyboard or input-method protocol here (not advertised), but on a real session host-level injection (uinput, the host compositor under winit) is outside what this compositor sees.
- On winit capture runs through the same code as headless (second EGL context, see Known limits), but the exclusion property is only tested on the headless path. The host compositor can still screenshot the window, overlay included.
- No dmabuf, cursor capture or toplevel capture exist, so there is nothing else to read the overlay today; that is a fact about the current feature set, not a guarantee.

**Test and demo affordances (loud on purpose).**
- `--test-input PATH` injects key events (`key a`, `down s`, `up s`) over a 0600 same-uid socket into the same `keyboard_input` function real keyboards use. It exists only with `--headless`; `main` refuses it otherwise. That is the whole protection: the headless backend opens no input device, so there is no real keyboard to impersonate. It must not be combined with a backend that has real input: any same-uid process could then press `a` for the user. The compositor prints a WARNING on start when it is on.
- `--dump-overlay PATH` makes the compositor write its own final frame, overlay included, to PATH as a PNG the first time each prompt is drawn. It is a deliberate read channel for the overlay, for anyone who can read PATH. It is how the tests show the overlay really was drawn. Do not use it for real. WARNING on start.
- `tests/trusted.rs` runs real headless compositors with a real Wayland client (`examples/testclient.rs`) and `harness/capture`'s `aurora-capture`:

        (cd harness/capture && cargo build --release)
        cd compositor && cargo build --release --examples && cargo test --release -- --nocapture

  It checks, on decoded pixels: a control capture contains the client window; the compositor's own frame shows 14k+ overlay-border pixels while a capture taken at the same time shows none and is byte-identical to a capture taken before the overlay; keys typed at an overlay never reach the focused client (its log shows `leave`, nothing, then `enter`), and a key typed after it does; `a`, `d`, Escape, timeout and withdrawal; refused peers (uid and cgroup); no overlay-related global; `--test-input` refused without `--headless`. `src/trusted/socket.rs` has unit tests for the allowlist and text cleaning.

## Capability indicator

While a domain holds a capability on the theme's `[indicator] classes` list (default `device:wayland`), the compositor draws a pill at the top-right: a dot and `Display: <domain>`; hover or click for a panel (what, which attested domain, held for how long, cap id). It is in the trusted layer: drawn last, after captures are served (so in none), above any fullscreen client, no protocol object, and the pointer over it is the compositor's. It learns of grants from the bus (`bus.cap.minted` and `bus.cap.revoked`, the daemon's own voice, plus the controller's `provenance.grant.held`, believed only from the handle's own minter), so it needs `--bus-socket`. It covers domains and nothing else: windowed apps launched as host processes (decision 0012) hold no grants and do not show. Decision 0016 says what is and is not covered. Tests: `tests/indicator.rs` (a fake busd, pixels of `--test-input dump PATH`, scale 1 and 1.45); end to end against a real grant: `demos/capability-indicator/run.sh`.

## Which domain a window belongs to

At connect the compositor reads the client's `SO_PEERCRED` pid and `/proc/<pid>/cgroup` (`src/peer.rs`, the same read the clipboard refusal makes) and, if the pid is under `.../aurora-domains/<name>`, records `<name>` on the client's `ClientState`. A window's title bar then carries a **badge**: a filled pill with the domain's name, drawn by the compositor into the bar. A title is whatever the client sends; the badge is not, so a host client titled with a domain's exact name gets no badge (`demos/windowed-domain` step 5). `--test-input state` reports `domain` per window (`null` for none) and the `deco: layout` log line ends ` domain=NAME` for a domain window only. A window with no domain (a host process, XWayland, a test client) is normal and unchanged. A client that draws its own decorations has no bar and so no badge. The attribution is decided once, for the pid that connected; a host process of the same user can move itself into a domain cgroup and would be labelled as that domain, which only makes it look more confined than it is. Decision 0022.

The dock's `run_windowed` no longer spawns anything: it sends `registry.launch@v1` to the controller, which creates the domain.

## Known limits of the backends

- **winit needs two EGL contexts.** Three wrong
  diagnoses preceded the real one, so the evidence is written down here.
  First it was blamed on a locked host screen: wrong, it failed the same way
  unlocked. Then on `submit().unwrap()` panicking after
  `eglSwapBuffersWithDamage` returned BAD_SURFACE: that panic was real and is
  fixed, but removing it only turned a crash into a window that stayed blank
  while every EGL call reported success.
  The actual cause: binding an offscreen texture makes Smithay call
  `eglMakeCurrent` with no surface (`GlesRenderer::bind` for a texture, and
  `wait`, `map_texture`, `with_context`). On this host -- NVIDIA 580, KWin,
  PLATFORM_WAYLAND_KHR -- re-binding the window surface afterwards hands out a
  back buffer that `eglSwapBuffers` does not present. Nothing fails, nothing
  logs, and the window shows nothing.
  Bisected with `examples/winit_bisect.rs`, which puts a colour on the window
  four ways, three seconds each: clearing the window directly is visible;
  the same clear with an offscreen texture bound first is not; a blit from an
  offscreen is not; nor is one with an explicit surfaceless `make_current`.
  Only the phase that never goes surfaceless appears. `examples/winit_red.rs`
  is the baseline it is measured against: a bare clear-and-swap, visible,
  which proves the window path itself works here.
  So `src/winit.rs` uses two contexts. The window's context A only ever
  binds the window, draws one texture over it and swaps; it never goes
  surfaceless. A second context B, shared with A (`EGLContext::new_shared`),
  with its own `GlesRenderer`, does everything else through the same
  `render::render_and_capture` as headless: scene, effects, capture read-back,
  trusted overlay, into a texture B owns, finished with `glFinish` before A
  samples it. B alone imports client buffers; A never sees a client surface.
  The output transform is `Normal` as in headless, and A applies the
  window flip (`Flipped180` frame transform). If B cannot be created winit
  falls back to the old direct render (no effects, no capture).
  Checked without a screen: `examples/winit_shared_check.rs` (B's texture read
  back through A's window, exact colour), and `aurora-capture` against a winit
  compositor decoding to the same pixels as headless, glass included.
  Checked by eye on KWin/NVIDIA 580: two clients mapped at (0,0) are visible
  in the window, upright, with the two-context path live -- so the window
  presents and the blit transform is right. `BISECT_PHASES=AE
  ./target/release/examples/winit_bisect` re-runs that check in isolation:
  RED (direct baseline) then CYAN (two-context path), 3s each, both visible.
  Input works: a real ghostty runs inside the nested compositor, takes
  pointer focus on a click and echoes typed keys, with the xkb seat reporting
  `Loaded Keymap name="English (US)"`. That makes the nested desktop usable
  and not merely visible.
  Resize: B's target is recreated at the new window size in the Redraw
  handler, and the output mode and capture constraints are re-synced there
  (`window_size()` reads the live window and can be ahead of the last
  `Resized` event). Driven through KWin scripting, captures decoded to the
  window's physical size at 6 sizes with the bars pixel-exact, and 90
  back-to-back resizes left GPU memory and RSS flat. That the window still
  presents after a resize is not visible to a program: `BISECT_PHASES=F
  ./target/release/examples/winit_bisect` is the by-eye check (magenta, white
  border, resize the window).
  Scale: the host reported 1.45 here (1296x846 logical, 1856x1160 physical).
  The output carries that scale (see "HiDPI"); the scene, fx and capture stay
  in the window's physical pixels, so a capture is 1856x1160 and is
  byte-identical to a headless `--headless=1856x1160 --scale 1.45` capture of
  the same scene.
  Fallback: `AURORA_TEST_NO_SHARED_EGL=1` makes winit behave as if B could
  not be created (WARNING on start; test only). Run that way it maps clients
  and runs, and capture fails cleanly with `Unknown`. Whether the window
  presents in that mode has not been seen.
  Pacing (300-frame windows, 60 Hz host): frame interval p50 16.67 ms, p99
  19-21 ms, max 29 ms; B's part 2-5 ms, the A blit plus swap under 0.5 ms.
  No dropped frames, no stall at the B-to-A switch.
- The startup log line `eglCreateSyncKHR ... EGL_SYNC_NATIVE_FENCE_FD_ANDROID
  specified valid fd but EGL_SYNC_STATUS is also being set` comes from Smithay
  probing native-fence support on the NVIDIA driver once at init. It is logged
  once and everything works afterwards. It is Smithay's call, not ours.
- Without a window, nothing draws. An empty compositor captures as one flat
  colour (the clear colour, 25,25,25). That is correct, not a failure.

## What from Phase 4 does NOT exist

- Glass and the switcher exist (see "Glass and the switcher"), but no window management beyond smallvil's move and resize grabs, and no animation: the switcher appears and changes between frames.
- No multi-monitor: one output.
- HiDPI: see "HiDPI" for what is and is not covered.
- No XWayland.
- No client-domain binding: clients are not tied to domains or capabilities.
- No secure attention key, no per-user secret on the prompt, no pointer interaction with it, attribution of a request to a domain only through the bus event (a same-uid process that can run code in any domain can still get that domain attested; otherwise it can only verify that the named domain exists and is attested; see "Trusted path" for what exists and what it does not guarantee).
- No dmabuf: no `linux-dmabuf`, so GL clients fall back to shm. Capture is
  shm only.
- No cursor capture (`paint_cursors`), no toplevel capture source, no
  rotated output.
- Capture is served on the next redraw, so a request waits up to one frame.
- Tests: the glass/switcher tests above and the trusted-path tests below; no test of the plain capture path beyond the manual runs in `demos/phase-0` and the control capture in `tests/trusted.rs`. The winit backend has no automated test (it needs a host window); it was checked by hand.

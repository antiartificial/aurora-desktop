# Atlas panel effects: compositor integration contract

## Current state

The compositor has a disabled-by-default theme policy in `fx::Theme::atlas_panel_fx` and an
`Fx::atlas_panel_effect_region` helper. The helper intersects a requested rectangle with its owner
window and caps both dimensions to the configured fraction. `MotionMode::Reduced` allows only a
static, event-driven result; `MotionMode::Off` rejects the effect. The policy does not activate the
render pipeline or schedule frames on its own.

The shell now has a trusted identity join that a future protocol can reuse: each live surface
descriptor carries the publisher identity stamped by controllerd, and the compositor independently
reads the Wayland client's domain from its kernel cgroup. Published surface chrome is bound only
when those identities agree, so a client cannot borrow another app's actions by copying its
`app_id` and title. The effect protocol must apply the same join to the requested owner surface.

The surface-scoped protocol is implemented in `compositor/protocols/aurora-atlas-panel-v1.xml`
and `compositor/src/atlas_panel_fx.rs`. Only controller-launched Atlas window domains see its global. A request must
name the caller's own mapped toplevel; a surface has one effect object; region bounds pass through
the existing theme policy; and submitted counts and normalized selection coordinates are clamped.
When the effect object is created, its policy event reports the current enabled state, region cap,
frame-rate limit, strength, and motion mode. After a theme reload, bound objects receive another
event only if that effective policy changed. No filenames, paths, or item lists are part of the
protocol. The compositor consumes this bounded state in `Fx::render_scene` and draws a clipped,
selection-centered glass bloom over Atlas's translucent panel and beneath later windows. Image, video, and document counts
adjust the bloom strength slightly; a bounded palette seed adds a small color variation. The effect
reuses the existing per-window blur result instead of running another blur-chain pass. Motion Off,
desktop-hidden, and fullscreen-covered states skip the panel shader work.

The shared Wayland presenter generates the protocol's client bindings and exposes
`au_wl_win_set_atlas_panel_state` for a window to submit a bounded logical region and aggregate
presentation hints. The submit API waits until the first surface buffer is committed before
creating the compositor object, then suppresses identical state updates. Atlas submits its active
view bounds, image/video/document counts gathered during the existing directory scan, and a
normalized selected-item center/count after a damaged frame. A per-process palette seed is used;
directory paths, filenames and item identities are not sent.

The presenter also exposes current theme policy to Atlas. When policy is enabled and motion is Full
or Reduced, Atlas draws the active list, icon, or Masonry content background with per-pixel alpha
on its existing ARGB8888 window surface. Disabled policy and Motion Off restore the opaque fallback.
This policy-controlled translucent panel base and the first compositor material are implemented.
The material reuses the window-glass blur when enabled; with glass disabled, it samples a separate
scene snapshot so the panel bloom remains available without a render-target feedback loop.
Fullscreen and desktop-hidden suspension are implemented. The renderer subtracts opaque regions from later windows in back-to-front stacking
order and skips the shader draw when they fully cover Atlas's panel. It uses Wayland surface
opaque-region declarations and treats X11 window bounds conservatively as opaque. Partially
visible panels still render normally. The compositor Settings panel has an **Effects** page with
controls for enable, strength, and maximum panel-region size. Its existing **Motion** page selects
Full, Reduced, or Off. Hands-on visual review remains open.

## Theme policy

The compositor accepts this optional section in `aurora-glass.toml`:

```toml
[atlas_panel_fx]
enabled = false
max_region_fraction = 0.40 # clamp: 0.05–0.45 of owner width and height
max_fps = 24               # clamp: 1–30; client remains responsible for frame requests
strength = 0.08            # clamp: 0.0–0.12
```

The default remains disabled. Enabling policy only grants permission to use the effect path; it
does not activate a shader or cause continuous redraws. The independent client-side Glass sidebar
toggle controls basic translucency.

## Client and protocol contract

The client and render path should remain surface-scoped and limited to the active Atlas content
panel. The first version can use transparent pixels in Atlas's existing ARGB8888 surface; a
separate effect surface is not required unless later rendering needs a stricter layer boundary:

1. Atlas submits its content-panel bounds for its own mapped toplevel. Transparent panel pixels
   reveal the scene below; text and controls remain sufficiently opaque for readability.
2. Atlas declares one window-local logical rectangle per commit. Coordinates use the panel
   surface's logical coordinate space, not output pixels. The compositor converts to device pixels,
   intersects with the actual owner geometry, and applies the theme's per-axis size cap. Invalid or
   off-window rectangles are ignored.
3. The declaration may contain only presentation signals: a bounded palette seed, aggregate file
   type counts, and selected item centers expressed as normalized coordinates. It must not include
   filenames, paths, file contents, or an unbounded per-item list. The compositor treats these
   values as untrusted input and clamps all counts and coordinates.
4. The compositor draws the effect behind the transparent panel surface. The foreground stays
   opaque enough to preserve readable text and controls. The effect is clipped to the validated
   region and never expands to the whole output.
5. Atlas requests a frame only while the panel is visible and changing. The compositor imposes
   `max_fps`; it does not run an animation timer just because policy is enabled. Under Reduced
   motion, Atlas submits a static state and requests a frame only when content or selection changes.
   Under Off, the compositor ignores the effect declaration and Atlas uses a flat opaque panel.
6. When the panel is unmapped, desktop-hidden, fully covered by opaque regions of later windows, or
   covered by fullscreen content, its effect is not drawn. Reopening or uncovering it uses the
   latest client state on the next frame.

The first visual version should use the existing compositor glass/backdrop pipeline and one
deterministic shader material. More elaborate dissolves and particle fields should remain a later
opt-in shader preset after the region protocol, clipping, and fullscreen suspension behavior are
working.

## Remaining work

- Keep redraws event-driven and within the configured `max_fps`; validate this in a live compositor,
  including selection changes and both motion modes.
- Verify the Settings controls persist through theme hot reload and review the visual result under
  Full, Reduced, and Off motion, with glass enabled and disabled.

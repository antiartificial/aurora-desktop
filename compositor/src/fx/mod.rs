//! Phase 1's look inside the compositor: glass (dual-Kawase blur of what is
//! behind a window, tint, highlight edge) and the window switcher, as render
//! passes, with parameters and shaders hot-reloaded from `contracts/theme/`.
//!
//! The scene is composed in an offscreen texture, window by window from the
//! back: before a window is drawn, everything below it is blurred (from a
//! shared downsampled prepass, see `blur`) and drawn under its rectangle. The
//! finished scene is blitted into the output
//! framebuffer. `render.rs` serves captures from that framebuffer afterwards
//! and draws the trusted overlay after that, so ordering is unchanged.
//!
//! **One fence a frame.** Every step here renders into a texture a later step
//! reads, and every one of them is on the SAME GL context, which orders them
//! for us. So no step waits on its own fence: a composed frame does ONE, on
//! the blit into the output framebuffer, which is what hands the result to the
//! capture path, the trusted overlay and (on winit) the window's context. (The
//! snapshot taken of a window on its way out does one more, because a read-back
//! may follow it; that is once per close, not once per frame.)
//!
//! Each wait that was there before cost an `eglCreateSync`, an `eglWaitSync`
//! and two `eglMakeCurrent` calls -- 28 of them a frame for a one-window scene
//! and 56 for four -- and that, not fill rate, was what a frame cost: a still
//! 1856x1160 scale-1.45 frame measured 47-55 ms with them and 3-5 ms without,
//! on a GPU busy with other work in both cases. `stats::note_wait` counts them
//! and `tests/budget.rs` asserts the count, which a loaded GPU cannot make flap.

pub mod blur;
pub mod edit;
pub mod switcher;
pub mod theme;

use std::{error::Error, path::PathBuf, time::{Duration, Instant}};

use smithay::{
    backend::{
        allocator::Fourcc,
        renderer::{
            Bind, Color32F, Frame, Offscreen, Renderer,
            element::{
                Element, RenderElement,
                surface::{WaylandSurfaceRenderElement, render_elements_from_surface_tree},
            },
            gles::{
                Capability, GlesFrame, GlesRenderer, GlesTarget, GlesTexProgram, GlesTexture,
                Uniform, UniformName, UniformType,
            },
        },
    },
    desktop::{PopupManager, Space, Window},
    output::Output,
    utils::{Buffer as BufferCoords, Logical, Physical, Point, Rectangle, Scale, Size, Transform},
};

use crate::stats::Phase;
use blur::{Chain, Kind, Progs, Scratch};
use theme::{BUILTIN_SHADERS, BUILTIN_THEME, Files, Glass, Precision, SHADERS, THEME_FILE, Theme, oklab_to_linear};

pub type Res<T> = Result<T, Box<dyn Error>>;
const POLL: Duration = Duration::from_millis(250);

/// Compositor policy for a future client-requested Atlas panel effect. The owner supplies a
/// requested sub-rectangle; [`Fx::atlas_panel_effect_region`] bounds it before a render pass uses it.
#[derive(Clone, Copy, Debug)]
pub struct AtlasPanelEffectPolicy {
    pub max_region_fraction: f32,
    pub max_fps: u8,
    pub strength: f32,
    /// Reduced motion permits an event-driven static effect but no time-based animation.
    pub animated: bool,
}

pub struct Fx {
    pub theme: Theme,
    files: Option<Files>,
    initialised: bool,
    next_poll: Instant,
    pending_changes: Option<Vec<bool>>,
    pub progs: [Option<GlesTexProgram>; 6], // down, up, glass, card, background, down0 (`theme::SHADERS`): each keeps its last good version
    pub switcher: switcher::Switcher,
    pub desktop_hidden: bool,
    pub desktop_transition: Option<(Instant, bool)>,
    scratch: Option<Scratch>,
    cards: Vec<GlesTexture>,
    /// Windows the user has asked to close, and the windows that are now leaving.
    ///
    /// A dead client has no pixels, so a window cannot be animated out of existence after the
    /// fact. It has to be PHOTOGRAPHED while it is still alive, and the only moment we know one
    /// is about to go is when we send it xdg_toplevel.close -- which is the user clicking the
    /// close button, the gesture this animation exists for. A client that quits of its own
    /// accord still vanishes in one frame, and that is a stated limit rather than a bug.
    closing: std::collections::HashMap<String, Closing>,
    /// Count of successful theme (file or shader) loads; tests and logs read it.
    pub loads: u32,
    /// The theme text when there is no theme directory: edits live here, for the session only.
    mem_text: Option<String>,
    /// Per-phase timing of the effects pass (`--frame-stats`); inert unless enabled.
    pub phases: crate::stats::Phases,
    glint_start: Instant,
}

fn uniform_names(i: usize) -> Vec<UniformName<'static>> {
    use UniformType::*;
    let l: &[(&'static str, UniformType)] = match i {
        0 | 1 | 5 => &[("halfpixel", _2f), ("offset", _1f), ("linear", _1f)],
        4 => &[("time", _1f), ("res", _2f), ("top", _3f), ("bottom", _3f), ("accent", _3f), ("reveal", _1f), ("aperture", _1f)],
        2 => &[("rect", _4f), ("texsize", _2f), ("radius", _1f), ("tint", _4f), ("edge", _4f), ("edge_width", _1f), ("lum_max", _1f), ("linear", _1f), ("glint_center", _2f), ("glint_color", _3f), ("glint_strength", _1f), ("glint_radius", _1f)],
        _ => &[("screen", _2f), ("pose", _4f), ("csize", _2f), ("focal", _1f), ("shade", _1f), ("sel", _1f), ("accent", _3f)],
    };
    l.iter().map(|(n, t)| UniformName::new(*n, *t)).collect()
}

impl Fx {
    pub fn new(dir: Option<PathBuf>) -> Fx {
        Fx {
            theme: Theme::default(),
            files: dir.map(Files::new),
            initialised: false,
            next_poll: Instant::now(),
            progs: Default::default(),
            switcher: Default::default(),
            desktop_hidden: false,
            desktop_transition: None,
            scratch: None,
            cards: vec![],
            closing: Default::default(),
            loads: 0,
            mem_text: None,
            phases: Default::default(),
            glint_start: Instant::now(),
            pending_changes: None,
        }
    }

    /// Read the theme file once, without a renderer, so settings that do not
    /// need one (the seat's keymap) are in force from the first frame. The
    /// first `poll` loads it again for real (and logs it).
    pub fn preload_theme(&mut self) {
        let text = match self.files.as_ref().and_then(|f| f.read_theme()) {
            Some(Ok(t)) => t,
            Some(Err(_)) => return,
            None => BUILTIN_THEME.to_string(),
        };
        if let Ok(t) = Theme::parse(&text) { self.theme = t; }
    }

    /// Check file stamps without rendering. The event loop calls this on its host-pump timer so
    /// hot reload remains live while an otherwise static desktop is idle. Only a real change
    /// requests a frame; `poll` applies the saved change set with the renderer.
    pub fn check_theme_files(&mut self) -> bool {
        if Instant::now() < self.next_poll {
            return false;
        }
        self.next_poll = Instant::now() + POLL;
        let changed = match &mut self.files {
            Some(files) => files.changed(),
            None if !self.initialised => vec![true; SHADERS.len() + 1],
            None => return false,
        };
        if changed.iter().any(|changed| *changed) {
            self.pending_changes = Some(changed);
            true
        } else {
            false
        }
    }

    /// Check the theme files (at most every 250 ms) and apply changes. A theme
    /// that does not parse, or a shader that does not compile, is logged and
    /// the previous good one stays in use; the compositor never stops for it.
    pub fn poll(&mut self, r: &mut GlesRenderer) {
        let changed = if let Some(changed) = self.pending_changes.take() {
            changed
        } else {
            if Instant::now() < self.next_poll {
                return;
            }
            self.next_poll = Instant::now() + POLL;
            match &mut self.files {
                Some(f) => f.changed(),
                None if !self.initialised => vec![true; SHADERS.len() + 1],
                None => return,
            }
        };
        self.initialised = true;
        if changed[0] {
            let text = match self.files.as_ref().and_then(|f| f.read_theme()) {
                Some(Ok(t)) => Some(t),
                Some(Err(e)) => { tracing::error!("theme: cannot read file, keeping last good: {e}"); None }
                None => Some(BUILTIN_THEME.to_string()),
            };
            if let Some(text) = text {
                match Theme::parse(&text) {
                    Ok(t) => { self.theme = t; self.loads += 1; tracing::info!("theme: loaded (glass {}, passes {}, radius {}, tint strength {}, switcher {:?})", self.theme.glass.enabled, self.theme.glass.blur_passes, self.theme.glass.blur_radius, self.theme.glass.tint.strength, self.theme.switcher.layout); }
                    Err(e) => tracing::error!("theme: rejected, keeping last good: {e}"),
                }
            }
        }
        for i in 0..SHADERS.len() {
            if !changed[i + 1] { continue; }
            let src = match self.files.as_ref().and_then(|f| f.read_shader(i)) {
                Some(Ok(s)) => s,
                Some(Err(e)) => { tracing::error!("theme: cannot read shader {}: {e}", SHADERS[i]); continue; }
                None => BUILTIN_SHADERS[i].to_string(),
            };
            match r.compile_custom_texture_shader(&src, &uniform_names(i)) {
                Ok(p) => { self.progs[i] = Some(p); self.loads += 1; tracing::info!("theme: shader {} compiled", SHADERS[i]); }
                Err(e) => {
                    tracing::error!("theme: shader {} failed to compile, keeping last good version: {e}", SHADERS[i]);
                    if self.progs[i].is_none() {
                        self.progs[i] = r.compile_custom_texture_shader(BUILTIN_SHADERS[i], &uniform_names(i)).ok();
                        tracing::warn!("theme: shader {} falls back to the built-in copy", SHADERS[i]);
                    }
                }
            }
        }
    }

    /// Write settings back to the theme file; hot reload then applies them like
    /// any hand edit. Nothing is written that `Theme::parse` or xkb would
    /// reject. With no theme directory the change applies to this session only.
    /// Returns the sentence to show the user.
    pub fn apply_edits(&mut self, edits: &[edit::Edit]) -> Result<String, String> {
        let path = self.files.as_ref().map(|f| f.dir.join(THEME_FILE));
        let current = match &path {
            Some(p) if p.exists() => std::fs::read_to_string(p).map_err(|e| format!("cannot read {}: {e}", p.display()))?,
            _ => self.mem_text.clone().unwrap_or_else(|| BUILTIN_THEME.to_string()),
        };
        let text = edit::apply(&current, edits)?;
        let t = Theme::parse(&text)?;
        let (a, b) = (&self.theme.input, &t.input);
        if (&a.rules, &a.model, &a.layout, &a.variant, &a.options) != (&b.rules, &b.model, &b.layout, &b.variant, &b.options) && !xkb_accepts(b) {
            return Err(format!("xkb has no keymap for layout {:?} variant {:?}; nothing was written", b.layout, b.variant));
        }
        match path {
            Some(p) => {
                let real = std::fs::canonicalize(&p).unwrap_or(p.clone());
                let tmp = real.with_extension("toml.tmp");
                std::fs::write(&tmp, &text).and_then(|_| std::fs::rename(&tmp, &real)).map_err(|e| format!("cannot write {}: {e}", real.display()))?;
                self.next_poll = Instant::now();
                tracing::info!("settings: wrote {} edit(s) to {}", edits.len(), real.display());
                Ok(format!("Saved to {}", real.display()))
            }
            None => {
                self.mem_text = Some(text);
                self.theme = t;
                Ok("No theme directory: applied for this session only".into())
            }
        }
    }

    pub fn ready(&self) -> bool { self.progs.iter().all(Option::is_some) }
    /// Whether the effects pipeline (not the plain renderer) draws this frame.
    pub fn active(&self, shell: &crate::shell::Shell, has_panel_effects: bool) -> bool {
        self.ready()
            && (self.theme.glass.enabled
                || (has_panel_effects && self.atlas_panel_effect_policy().is_some())
                || self.switcher.open
                || self.desktop_hidden
                || self.desktop_transition.is_some()
                || shell.wants_pipeline())
    }

    pub fn needs_animation_frame(&self, shell: &crate::shell::Shell) -> bool {
        let switcher = &self.switcher;
        let tween_live = |at: Option<Instant>| at.is_some_and(|t| t.elapsed() < switcher::TWEEN);
        if tween_live(switcher.entered_at)
            || tween_live(switcher.pose_at)
            || tween_live(switcher.closing_at)
            || self.desktop_transition.is_some()
        {
            return true;
        }
        if self.closing.values().any(|c| {
            c.gone.as_ref().is_some_and(|a| {
                crate::shell::motion::window_departure(a.elapsed_ms(), self.theme.motion.mode)
                    .is_some()
            })
        }) {
            return true;
        }
        self.theme.glint.enabled
            && self.theme.motion.mode == theme::MotionMode::Full
            && shell.hover.is_some()
            && !shell.freeze_time
    }

    /// Return the optional Atlas effect budget. This setting alone never activates the render
    /// pipeline or schedules frames; callers need a visible effect region before drawing.
    pub fn atlas_panel_effect_policy(&self) -> Option<AtlasPanelEffectPolicy> {
        let fx = self.theme.atlas_panel_fx;
        if !fx.enabled || self.theme.motion.mode == theme::MotionMode::Off {
            return None;
        }
        Some(AtlasPanelEffectPolicy {
            max_region_fraction: fx.max_region_fraction,
            max_fps: if self.theme.motion.mode == theme::MotionMode::Reduced {
                1
            } else {
                fx.max_fps
            },
            strength: fx.strength,
            animated: self.theme.motion.mode == theme::MotionMode::Full,
        })
    }

    /// Intersect and cap a client-requested effect rectangle to its owning window. Width and
    /// height are each bounded by the policy fraction, preventing one panel effect from growing
    /// into a full-output shader. The helper is deliberately inert unless the theme opted in.
    pub fn atlas_panel_effect_region(
        &self,
        owner: Rectangle<i32, Physical>,
        requested: Rectangle<i32, Physical>,
    ) -> Option<Rectangle<i32, Physical>> {
        let policy = self.atlas_panel_effect_policy()?;
        if owner.size.w <= 0 || owner.size.h <= 0 || requested.size.w <= 0 || requested.size.h <= 0
        {
            return None;
        }
        let ox0 = owner.loc.x as i64;
        let oy0 = owner.loc.y as i64;
        let ox1 = ox0 + owner.size.w as i64;
        let oy1 = oy0 + owner.size.h as i64;
        let x0 = (requested.loc.x as i64).max(ox0);
        let y0 = (requested.loc.y as i64).max(oy0);
        let x1 = ((requested.loc.x as i64) + requested.size.w as i64).min(ox1);
        let y1 = ((requested.loc.y as i64) + requested.size.h as i64).min(oy1);
        if x1 <= x0 || y1 <= y0 {
            return None;
        }

        let max_w = ((owner.size.w as f32 * policy.max_region_fraction).floor() as i64).max(1);
        let max_h = ((owner.size.h as f32 * policy.max_region_fraction).floor() as i64).max(1);
        let w = (x1 - x0).min(max_w);
        let h = (y1 - y0).min(max_h);
        let cx = (x0 + x1) / 2;
        let cy = (y0 + y1) / 2;
        let rx = (cx - w / 2).clamp(ox0, ox1 - w);
        let ry = (cy - h / 2).clamp(oy0, oy1 - h);
        Some(Rectangle::new(
            (rx as i32, ry as i32).into(),
            (w as i32, h as i32).into(),
        ))
    }

    /// Whether the blur chain holds and averages linear light.
    pub fn linear(&self) -> bool {
        let g = &self.theme.glass;
        g.linear_blur && g.precision != Precision::Srgb8
    }

    fn ensure(&mut self, r: &mut GlesRenderer, size: Size<i32, Physical>) -> Res<()> {
        let passes = self.theme.glass.blur_passes as usize;
        let format = chain_format(r, self.theme.glass.precision);
        if self.scratch.as_ref().is_some_and(|s| s.size == (size.w, size.h) && s.passes == passes && s.format == format) { return Ok(()); }
        let chain = |r: &mut GlesRenderer, start: u32| -> Res<Chain> {
            let lvl = |r: &mut GlesRenderer, k: u32| make_tex_fmt(r, format, (size.w >> k).max(1), (size.h >> k).max(1));
            let (mut down, mut up) = (vec![], vec![]);
            for k in 1..=passes as u32 { down.push(lvl(r, start + k)?); }
            for k in 0..passes as u32 { up.push(lvl(r, start + k)?); }
            Ok(Chain { down, up })
        };
        let scene = make_tex(r, size.w, size.h)?;
        let half = make_tex_fmt(r, format, (size.w >> 1).max(1), (size.h >> 1).max(1))?;
        let quarter = make_tex_fmt(r, format, (size.w >> 2).max(1), (size.h >> 2).max(1))?;
        let (window, chrome) = (chain(r, Kind::Window.start())?, chain(r, Kind::Chrome.start())?);
        tracing::info!("glass: blur chain {format:?} {}, {passes} passes, {}x{}", if self.linear() { "holding sqrt(linear light)" } else { "holding encoded sRGB (not linear)" }, size.w, size.h);
        self.scratch = Some(Scratch { size: (size.w, size.h), passes, format, scene, half, quarter, window, chrome, valid: false, dirty: vec![], share: true });
        Ok(())
    }

    /// Compose the scene (and the switcher, if open) and blit it to `fb`.
    pub fn render_scene(
        &mut self,
        r: &mut GlesRenderer,
        fb: &mut GlesTarget<'_>,
        output: &Output,
        size: Size<i32, Physical>,
        space: &Space<Window>,
        shell: &mut crate::shell::Shell,
        panel_effects: &std::collections::HashMap<
            smithay::reexports::wayland_server::backend::ObjectId,
            crate::atlas_panel_fx::PanelEffectState,
        >,
        panels_suspended: bool,
    ) -> Res<()> {
        self.ensure(r, size)?;
        shell.prepare(r, size, self.theme.motion.mode)?;
        let scale = output.current_scale().fractional_scale();
        let linear = self.linear();
        // The theme speaks logical pixels: radii, edge width and blur spread grow with the scale.
        let mut glass = self.theme.glass.clone();
        glass.corner_radius *= scale as f32;
        glass.blur_radius *= scale as f32;
        glass.edge.width *= scale as f32;
        let chrome_radius = glass.chrome.blur_radius * scale as f32;
        let full = Rectangle::<i32, Physical>::from_size(size);
        let (Some(down), Some(up), Some(glass_p), Some(bg_p), Some(down0)) = (&self.progs[0], &self.progs[1], &self.progs[2], &self.progs[4], &self.progs[5]) else { return Err("shaders missing".into()) };
        let bp = Progs { down0, down, up };
        let s = self.scratch.as_mut().unwrap();
        s.share = self.theme.glass.share_prepass;
        {
            let mut t = r.bind(&mut s.scene)?;
            let mut f = r.render(&mut t, size, Transform::Normal)?;
            f.clear(Color32F::new(crate::render::CLEAR[0], crate::render::CLEAR[1], crate::render::CLEAR[2], 1.0), &[full])?;
            shell.draw_background(&mut f, bg_p, size, self.theme.motion.mode)?;
            let sy = f.finish()?; self.phases.lap(Phase::Scene, &sy);
        }
        s.reset();
        // Where this output sits in the global space, in device pixels. Every rectangle below
        // comes from the space and is therefore GLOBAL; subtracting this makes it local to the
        // surface being drawn. For a single output at the origin it is (0, 0) and nothing
        // changes, which is why adding multi-output does not move a single-output pixel.
        let origin: Point<i32, Physical> = space
            .output_geometry(output)
            .map(|g| g.loc.to_physical_precise_round(scale))
            .unwrap_or_default();
        let desktop_alpha = if let Some((started, hiding)) = self.desktop_transition {
            let t = (started.elapsed().as_secs_f32() / 0.24).clamp(0.0, 1.0);
            let ease = 1.0 - (1.0 - t).powi(3);
            if hiding { 1.0 - ease } else { ease }
        } else if self.desktop_hidden {
            0.0
        } else {
            1.0
        };
        let local = |r: Rectangle<i32, Physical>| {
            Rectangle::<i32, Physical>::new((r.loc.x - origin.x, r.loc.y - origin.y).into(), r.size)
        };
        // A client window has an opaque rectangular surface bound. Panels hidden beneath the
        // union of later windows need no shader work. Keep partial overlaps enabled; their exact
        // visible shapes are still determined by normal scene composition.
        let windows: Vec<_> = space
            .elements()
            .map(|window| {
                let geometry = space
                    .element_geometry(window)
                    .map(|geometry| local(crate::scale::rect_to_physical(geometry, scale)));
                let opaque_regions =
                    if smithay::wayland::seat::WaylandFocus::wl_surface(window).is_some() {
                        let output_loc = space
                            .output_geometry(output)
                            .map(|g| g.loc)
                            .unwrap_or_default();
                        let surface_loc = space.element_location(window).unwrap_or_default()
                            - output_loc
                            - window.geometry().loc;
                        window_client_elements_alpha(r, window, surface_loc, scale, 1.0)
                            .iter()
                            .flat_map(|element| {
                                let geometry = element.geometry(Scale::from(scale));
                                element.opaque_regions(Scale::from(scale)).into_iter().map(
                                    move |region| {
                                        Rectangle::<i32, Physical>::new(
                                            (
                                                geometry.loc.x.saturating_add(region.loc.x),
                                                geometry.loc.y.saturating_add(region.loc.y),
                                            )
                                                .into(),
                                            region.size,
                                        )
                                    },
                                )
                            })
                            .collect::<Vec<_>>()
                    } else if window.x11_surface().is_some() {
                        geometry.into_iter().collect()
                    } else {
                        Vec::new()
                    };
                opaque_regions
            })
            .collect();
        // Popups must be drawn above server-side decorations. Smithay's Window helper returns
        // popup elements before the parent surface, so drawing them in the normal window pass
        // lets the title bar cover a menu opened near the top edge.
        let mut popup_layers = Vec::new();
        for (i, w) in space.elements().enumerate() {
            let geo_full = local(crate::scale::rect_to_physical(space.element_geometry(w).ok_or("window without geometry")?, scale));
            // A window entirely off this output is not this output's business. Without this
            // every output draws every window, which on two monitors means the same window
            // twice, once in the wrong place.
            if geo_full.loc.x >= size.w || geo_full.loc.y >= size.h
                || geo_full.loc.x + geo_full.size.w <= 0 || geo_full.loc.y + geo_full.size.h <= 0 {
                continue;
            }
            // Is this window still arriving? Alpha goes into the surfaces as they are built;
            // the shrink is applied to every destination rectangle that makes up the window --
            // its glass, its title bar and its surfaces -- about the window's own centre, so it
            // grows into place as one object instead of coming apart.
            let arrival = crate::windeco::win_key(w)
                .and_then(|k| shell.window_arrival(&k, self.theme.motion.mode));
            let (arrival_alpha, arrival_scale) = arrival.unwrap_or((1.0, 1.0));
            let alpha = arrival_alpha * desktop_alpha;
            if alpha < 0.99 && std::env::var_os("AURORA_TRACE_WINDOW_ALPHA").is_some() {
                tracing::warn!(
                    key = ?crate::windeco::win_key(w),
                    arrival_alpha,
                    desktop_alpha,
                    alpha,
                    "window surface is being faded"
                );
            }
            let k = arrival_scale * (1.0 - 0.08 * (1.0 - desktop_alpha));
            let geo = scale_about(geo_full, geo_full, k);
            let panel_effect = if panels_suspended
                || alpha <= 0.01
                || self.theme.motion.mode == theme::MotionMode::Off
            {
                None
            } else {
                smithay::wayland::seat::WaylandFocus::wl_surface(w).and_then(|surface| {
                    panel_effects.get(&smithay::reexports::wayland_server::Resource::id(
                        surface.as_ref(),
                    ))
                })
            };
            let panel_effect_visible = panel_effect.is_some_and(|effect| {
                let local_region = Rectangle::<i32, Physical>::new(
                    (
                        geo_full.loc.x.saturating_add(effect.region.loc.x),
                        geo_full.loc.y.saturating_add(effect.region.loc.y),
                    )
                        .into(),
                    effect.region.size,
                );
                let region = scale_about(local_region, geo_full, k);
                let x0 = region.loc.x.max(0);
                let y0 = region.loc.y.max(0);
                let x1 = region.loc.x.saturating_add(region.size.w).min(size.w);
                let y1 = region.loc.y.saturating_add(region.size.h).min(size.h);
                if x1 <= x0 || y1 <= y0 {
                    return false;
                }
                let region =
                    Rectangle::<i32, Physical>::new((x0, y0).into(), (x1 - x0, y1 - y0).into());
                let covers = windows
                    .iter()
                    .skip(i + 1)
                    .flat_map(|regions| regions.iter())
                    .filter_map(|cover| {
                        let cx0 = cover.loc.x.max(0);
                        let cy0 = cover.loc.y.max(0);
                        let cx1 = cover.loc.x.saturating_add(cover.size.w).min(size.w);
                        let cy1 = cover.loc.y.saturating_add(cover.size.h).min(size.h);
                        (cx1 > cx0 && cy1 > cy0).then(|| {
                            Rectangle::new((cx0, cy0).into(), (cx1 - cx0, cy1 - cy0).into())
                        })
                    })
                    .collect::<Vec<_>>();
                has_uncovered_area(region, &covers)
            });
            let ol: Point<i32, smithay::utils::Logical> = space
                .output_geometry(output)
                .map(|g| g.loc)
                .unwrap_or_default();
            let surface_loc = space.element_location(w).unwrap_or_default() - ol - w.geometry().loc;
            let els = window_client_elements_alpha(r, w, surface_loc, scale, alpha);
            let popups = popup_elements_alpha(r, w, surface_loc, scale, alpha);
            if !popups.is_empty() {
                popup_layers.push((popups, geo_full, k));
            }
            // Everything this window puts in the scene: its glass, and its surfaces (which may overhang it).
            let mut touched = els.iter().map(|e| e.geometry(Scale::from(scale))).fold(rect_of(geo), |a, g| union(a, rect_of(g)));
            if glass.enabled { blur::backdrop(r, s, &bp, Kind::Window, rect_of(geo), glass.blur_radius, linear, &mut self.phases)?; }
            // The title bar hangs above the window: window glass, then the bar (chrome glass and its
            // texture), then the client's surfaces. The bar's texture reaches a corner radius below
            // its edge, under the client, so the glass's rounded bottom corners are hidden by it.
            let bar = shell.deco_draw(i).map(|d| (d.tex, d.dst));
            let split = bar.is_some();
            let panel_material = panel_effect
                .filter(|_| panel_effect_visible)
                .and_then(|effect| {
                    let local_region = Rectangle::<i32, Physical>::new(
                        (
                            geo_full.loc.x.saturating_add(effect.region.loc.x),
                            geo_full.loc.y.saturating_add(effect.region.loc.y),
                        )
                            .into(),
                        effect.region.size,
                    );
                    let region = scale_about(local_region, geo_full, k);
                    let x0 = region.loc.x.max(0);
                    let y0 = region.loc.y.max(0);
                    let x1 = region.loc.x.saturating_add(region.size.w).min(size.w);
                    let y1 = region.loc.y.saturating_add(region.size.h).min(size.h);
                    if x1 <= x0 || y1 <= y0 {
                        return None;
                    }
                    let clipped =
                        Rectangle::<i32, Physical>::new((x0, y0).into(), (x1 - x0, y1 - y0).into());
                    let total = effect
                        .image_count
                        .saturating_add(effect.video_count)
                        .saturating_add(effect.document_count);
                    let density = (total as f32).sqrt().min(10.0) / 10.0;
                    let focus = if effect.selected_count > 0 { 1.0 } else { 0.48 };
                    let strength = (self.theme.atlas_panel_fx.strength
                        * (0.62 + density * 0.38)
                        * focus
                        * alpha)
                        .clamp(0.0, 0.24);
                    let (cx, cy) = effect
                        .selected_center
                        .map(|(x, y)| {
                            (
                                x as f32 * region.size.w as f32 / 10_000.0,
                                y as f32 * region.size.h as f32 / 10_000.0,
                            )
                        })
                        .unwrap_or((region.size.w as f32 * 0.5, region.size.h as f32 * 0.5));
                    let center = scale_about(
                        Rectangle::<i32, Physical>::new(
                            (
                                region.loc.x + cx.round() as i32,
                                region.loc.y + cy.round() as i32,
                            )
                                .into(),
                            (1, 1).into(),
                        ),
                        geo_full,
                        k,
                    );
                    let mut color = oklab_to_linear(self.theme.glint.colour);
                    let seed_tint = ((effect.palette_seed & 0xff) as f32 / 255.0 - 0.5) * 0.12;
                    color[0] = (color[0] + seed_tint).clamp(0.0, 1.0);
                    Some((
                        clipped,
                        (center.loc.x - clipped.loc.x) as f32,
                        (center.loc.y - clipped.loc.y) as f32,
                        color,
                        strength,
                    ))
                });
            // Atlas's client surface is translucent where the bloom should show and opaque
            // around text and controls. Snapshot the current scene before binding it as the
            // render target when ordinary glass is disabled.
            if !glass.enabled && panel_material.is_some() {
                let snapshot_size =
                    Size::<i32, Physical>::from((s.half.width() as i32, s.half.height() as i32));
                let mut target = r.bind(&mut s.half)?;
                let mut snapshot = r.render(&mut target, snapshot_size, Transform::Normal)?;
                let src = Rectangle::<f64, BufferCoords>::from_size(
                    (size.w as f64, size.h as f64).into(),
                );
                let dst = Rectangle::<i32, Physical>::from_size(snapshot_size);
                snapshot.render_texture_from_to(
                    &s.scene,
                    src,
                    dst,
                    &[dst],
                    &[],
                    Transform::Normal,
                    1.0,
                    None,
                    &[],
                )?;
                let sync = snapshot.finish()?;
                drop(target);
                wait(r, sync)?;
            }
            {
                let mut t = r.bind(&mut s.scene)?;
                let mut f = r.render(&mut t, size, Transform::Normal)?;
                if glass.enabled {
                    draw_glass(
                        &mut f,
                        glass_p,
                        &s.window.up[0],
                        geo,
                        size,
                        &glass,
                        0.0,
                        linear,
                    )?;
                    self.phases.surfaces += 1;
                }
                if let Some((clipped, cx, cy, color, strength)) = panel_material {
                    let mut panel_glass = glass.clone();
                    panel_glass.corner_radius = 0.0;
                    panel_glass.edge.strength = 0.0;
                    panel_glass.edge.width = 0.0;
                    panel_glass.tint.strength = (panel_glass.tint.strength * 0.4).clamp(0.0, 0.12);
                    let backdrop = if glass.enabled {
                        &s.window.up[0]
                    } else {
                        &s.half
                    };
                    draw_glass_glint(
                        &mut f,
                        glass_p,
                        backdrop,
                        clipped,
                        size,
                        &panel_glass,
                        0.0,
                        linear,
                        (cx, cy),
                        color,
                        strength,
                        (self.theme.glint.radius * scale as f32).max(24.0),
                    )?;
                    self.phases.surfaces += 1;
                    touched = union(touched, rect_of(clipped));
                }
                if !split {
                    draw_elements_scaled(&mut f, &els, scale, k, Some(geo_full))?;
                }
                let sy = f.finish()?;
                self.phases.lap(Phase::Composite, &sy);
            }
            if let Some((tex, dst)) = bar {
                s.mark_dirty(rect_of(geo));
                let bg = scale_about(local(Rectangle::<i32, Physical>::new((dst.x, dst.y).into(), (dst.w, dst.h).into())), geo_full, k);
                if glass.enabled { blur::backdrop(r, s, &bp, Kind::Chrome, rect_of(bg), chrome_radius, linear, &mut self.phases)?; }
                {
                    let mut t = r.bind(&mut s.scene)?;
                    let mut f = r.render(&mut t, size, Transform::Normal)?;
                    if glass.enabled {
                        let mut g = chrome_glass(&glass);
                        g.corner_radius = shell.dock_radius();
                        draw_glass(&mut f, glass_p, &s.chrome.up[0], bg, size, &g, glass.chrome.luminance_max, linear)?;
                        self.phases.surfaces += 1;
                    }
                    // The bar fades and shrinks with the window it belongs to. Drawing it at
                    // full opacity over a half-faded client would make the chrome look like it
                    // had arrived first and been waiting.
                    crate::shell::draw_tex_alpha(&mut f, tex,
                        crate::shell::layout::Rect { x: bg.loc.x, y: bg.loc.y, w: bg.size.w, h: bg.size.h }, alpha)?;
                    draw_elements_scaled(&mut f, &els, scale, k, Some(geo_full))?;
                    let sy = f.finish()?; self.phases.lap(Phase::Composite, &sy);
                }
                touched = union(touched, rect_of(bg));
            }
            // Fine boundaries make resize edges legible against the live desktop.
            // Corner grips are deliberately confined to the top window so the hint
            // reads as an affordance instead of a repeated decoration pattern.
            if shell.deco_on() && alpha > 0.01 {
                let bounds = geo;
                let edge = (1.25 * scale as f32).round().max(1.0) as i32;
                let grip = (13.0 * scale as f32).round().max(7.0) as i32;
                let count = space.elements().count();
                let front = i + 1 == count;
                let faint = Color32F::new(0.88, 0.91, 1.0, 0.20 * alpha);
                let handle =
                    Color32F::new(0.93, 0.97, 1.0, (if front { 0.76 } else { 0.28 }) * alpha);
                let full = Rectangle::<i32, Physical>::from_size(size);
                let mut t = r.bind(&mut s.scene)?;
                let mut f = r.render(&mut t, size, Transform::Normal)?;
                for rect in [
                    Rectangle::new(
                        (bounds.loc.x, bounds.loc.y).into(),
                        (bounds.size.w, edge).into(),
                    ),
                    Rectangle::new(
                        (bounds.loc.x, bounds.loc.y + bounds.size.h - edge).into(),
                        (bounds.size.w, edge).into(),
                    ),
                    Rectangle::new(
                        (bounds.loc.x, bounds.loc.y).into(),
                        (edge, bounds.size.h).into(),
                    ),
                    Rectangle::new(
                        (bounds.loc.x + bounds.size.w - edge, bounds.loc.y).into(),
                        (edge, bounds.size.h).into(),
                    ),
                ] {
                    f.draw_solid(rect, &[full], faint)?;
                }
                for (x, y, right, bottom) in [
                    (bounds.loc.x, bounds.loc.y, false, false),
                    (bounds.loc.x + bounds.size.w, bounds.loc.y, true, false),
                    (bounds.loc.x, bounds.loc.y + bounds.size.h, false, true),
                    (
                        bounds.loc.x + bounds.size.w,
                        bounds.loc.y + bounds.size.h,
                        true,
                        true,
                    ),
                ] {
                    let hx = if right { x - grip } else { x };
                    let hy = if bottom { y - edge } else { y };
                    let vx = if right { x - edge } else { x };
                    let vy = if bottom { y - grip } else { y };
                    f.draw_solid(
                        Rectangle::new((hx, hy).into(), (grip, edge).into()),
                        &[full],
                        handle,
                    )?;
                    f.draw_solid(
                        Rectangle::new((vx, vy).into(), (edge, grip).into()),
                        &[full],
                        handle,
                    )?;
                }
                let sy = f.finish()?;
                self.phases.lap(Phase::Composite, &sy);
            }
            use smithay::backend::renderer::Texture as _;
            // If the user has asked this window to close, keep a fresh picture of it. One blit
            // for one window, only between the click and the client actually going.
            if let Some(key) = crate::windeco::win_key(w) {
                // ONCE, on the first frame after the close was asked for -- not every frame.
                // Re-photographing looked like the careful choice (a client that puts up "save
                // your work?" would otherwise be remembered from before the dialog), and it cost
                // exactly the thing the animation is for: the LAST frame a dying client commits
                // is a half-painted one, so the departure faded a torn window. One early picture
                // of a healthy window beats a fresh picture of a broken one.
                if self.closing.get(&key).is_some_and(|c| c.gone.is_none() && c.tex.is_none()) {
                    // The picture is the CLIENT's surfaces, at the window's own size. Not the
                    // title bar: the bar is the compositor's, it hangs above the window's
                    // rectangle, and folding it in means reconciling two coordinate spaces for
                    // a 130 ms fade. I tried and got it wrong twice before deciding a correct
                    // simple departure beats an incorrect elaborate one. The window keeps its
                    // chrome until the frame it leaves and then fades without it.
                    // Sized and positioned exactly as the switcher sizes its cards, because the
                    // switcher demonstrably produces correct pictures of windows. Deriving the
                    // size from the SPACE's element geometry instead looked equivalent and was
                    // not: the picture came out offset, so the departure faded a window with its
                    // top row and left column cut off.
                    let gsz: Size<i32, Physical> = w.geometry().size.to_physical_precise_round(scale);
                    let csz: Size<i32, Physical> = (gsz.w.max(1), gsz.h.max(1)).into();
                    let local = window_elements(r, w, smithay::utils::Point::<i32, smithay::utils::Logical>::from((0, 0)) - w.geometry().loc, scale);
                    // ONLY when there is something to photograph. A window stays in the space
                    // for a frame or two after its surface dies, and those frames have no
                    // elements -- the first version of this took the good picture and then
                    // overwrote it with a cleared texture on the very next frame, so the
                    // departure animated a transparent rectangle. It drew, it logged, and
                    // nothing was on screen.
                    if !local.is_empty() {
                        let need = self.closing[&key].tex.as_ref().map(|t| t.size()).map(|s| (s.w, s.h)) != Some((csz.w, csz.h));
                        if need {
                            self.closing.get_mut(&key).unwrap().tex = Some(make_tex(r, csz.w, csz.h)?);
                        }
                        let c = self.closing.get_mut(&key).unwrap();
                        // Where that picture belongs on screen: the window's own rectangle.
                        let at: smithay::utils::Point<i32, Physical> =
                            space.element_location(w).unwrap_or_default().to_physical_precise_round(scale);
                        c.geo = Rectangle::<i32, Physical>::new(at, csz);
                        if let Some(tex) = c.tex.as_mut() {
                            let mut t = r.bind(tex)?;
                            let mut f = r.render(&mut t, csz, Transform::Normal)?;
                            f.clear(Color32F::new(0.0, 0.0, 0.0, 0.0), &[Rectangle::from_size(csz)])?;
                            draw_elements(&mut f, &local, scale)?;
                            let sy = f.finish()?;
                            wait(r, sy)?;
                            drop(t);
                            if let Some(dir) = std::env::var_os("AURORA_SNAP_DUMP") {
                                let p = std::path::Path::new(&dir).join("snapshot.png");
                                if let Err(e) = crate::trusted::dump::write_texture(r, self.closing[&key].tex.as_ref().unwrap(), csz, &p) {
                                    tracing::error!("snapshot dump failed: {e}");
                                } else {
                                    tracing::info!("snapshot dumped to {}", p.display());
                                }
                            }
                        }
                    }
                }
            }
            s.mark_dirty(touched);
        }

        if !popup_layers.is_empty() {
            let mut damages = Vec::new();
            {
                let mut t = r.bind(&mut s.scene)?;
                let mut f = r.render(&mut t, size, Transform::Normal)?;
                for (elements, about, k) in &popup_layers {
                    draw_elements_scaled(&mut f, elements, scale, *k, Some(*about))?;
                    damages.extend(
                        elements
                            .iter()
                            .map(|element| rect_of(element.geometry(Scale::from(scale)))),
                    );
                }
                let sy = f.finish()?;
                self.phases.lap(Phase::Composite, &sy);
            }
            for rect in damages {
                s.mark_dirty(rect);
            }
        }

        // Windows that have gone: their last picture, fading and shrinking where they were.
        // Drawn after the live ones, because a window that is leaving was on top of whatever it
        // was covering and should not suddenly fall behind it on its way out.
        use smithay::backend::renderer::Texture as _;
        // AURORA_SNAP_DEBUG draws every snapshot opaque over the window it was taken of. It is
        // kept because it is what settled this: the departure LOOKED offset, and overlaying the
        // picture on the live window showed it lining up exactly -- so the geometry was right
        // all along and what I had been reading as a bug was the client's own last frame, drawn
        // while it tore itself down.
        let snap_debug = std::env::var_os("AURORA_SNAP_DEBUG").is_some();
        let leaving: Vec<(Rectangle<i32, Physical>, f32, f32)> = self
            .closing
            .values()
            .filter_map(|c| {
                if snap_debug && c.tex.is_some() {
                    return Some((c.geo, 1.0, 1.0));
                }
                let a = c.gone.as_ref()?;
                let (alpha, k) = crate::shell::motion::window_departure(a.elapsed_ms(), self.theme.motion.mode)?;
                c.tex.as_ref().map(|_| (c.geo, alpha, k))
            })
            .collect();
        if !leaving.is_empty() {
            let keys: Vec<String> = self.closing.keys().cloned().collect();
            let sy = {
                let mut t = r.bind(&mut s.scene)?;
                let mut f = r.render(&mut t, size, Transform::Normal)?;
                for k in &keys {
                let Some(c) = self.closing.get(k) else { continue };
                let (alpha, sc) = if snap_debug {
                    (1.0f32, 1.0f32)
                } else {
                    let Some(a) = c.gone.as_ref() else { continue };
                    let Some(v) = crate::shell::motion::window_departure(a.elapsed_ms(), self.theme.motion.mode) else { continue };
                    v
                };
                let Some(tex) = c.tex.as_ref() else { continue };
                let dst = scale_about(c.geo, c.geo, sc);
                let ts = tex.size();
                let src = Rectangle::<f64, BufferCoords>::from_size((ts.w as f64, ts.h as f64).into());
                // The damage rect is RELATIVE TO dst, not absolute. Passing the absolute
                // rectangle clipped the drawing by exactly dst's own offset -- which is why a
                // closing window lost a strip off its left and top the size of wherever it
                // happened to be on screen. draw_elements, four hundred lines below, has always
                // passed `from_size(dst.size)`; I did not read it closely enough.
                f.render_texture_from_to(tex, src, dst, &[Rectangle::from_size(dst.size)], &[], Transform::Normal, alpha, None, &[])?;
            }
                f.finish()?
            };
            self.phases.lap(Phase::Composite, &sy);
            for (g, _, _) in &leaving {
                s.mark_dirty(rect_of(*g));
            }
        }
        // The dock, the clock and the menus live on ONE output. They are the session's chrome,
        // not the display's: two docks is two of something there is one of, and a desktop menu
        // that opened on both would have two of them answering one right-click. The first
        // output is the primary, which is also the one at the origin.
        let primary = space.outputs().next().map(|o| o == output).unwrap_or(true);
        if let Some((tex, panel)) = shell.dock_draw(size).filter(|_| primary) {
            let geo = Rectangle::<i32, Physical>::new((panel.x, panel.y).into(), (panel.w, panel.h).into());
            if glass.enabled { blur::backdrop(r, s, &bp, Kind::Chrome, rect_of(geo), chrome_radius, linear, &mut self.phases)?; }
            {
                let mut t = r.bind(&mut s.scene)?;
                let mut f = r.render(&mut t, size, Transform::Normal)?;
                if glass.enabled {
                    let mut g = chrome_glass(&glass);
                    g.corner_radius = shell.dock_radius();
                    let layout = shell.layout(size.w, size.h);
                    let glint = shell.hover
                        .and_then(|i| layout.items.get(i))
                        .filter(|_| self.theme.glint.enabled && self.theme.motion.mode != theme::MotionMode::Off)
                        .map(|item| {
                            let glint_t = if shell.freeze_time {
                                0.0
                            } else {
                                self.glint_start.elapsed().as_secs_f32()
                            };
                            let strength = theme::glint_strength(
                                &self.theme.glint, self.theme.motion.mode, true,
                                glint_t,
                            );
                            (
                                (item.x + item.w / 2 - geo.loc.x) as f32,
                                (item.y + item.h / 2 - geo.loc.y) as f32,
                                oklab_to_linear(self.theme.glint.colour),
                                strength,
                                self.theme.glint.radius * scale as f32,
                            )
                        });
                    if let Some((cx, cy, color, strength, radius)) = glint {
                        draw_glass_glint(&mut f, glass_p, &s.chrome.up[0], geo, size, &g,
                            glass.chrome.luminance_max, linear, (cx, cy), color, strength, radius)?;
                    } else {
                        draw_glass(&mut f, glass_p, &s.chrome.up[0], geo, size, &g,
                            glass.chrome.luminance_max, linear)?;
                    }
                    self.phases.surfaces += 1;
                }
                crate::shell::draw_tex(&mut f, tex, panel)?;
                let sy = f.finish()?; self.phases.lap(Phase::Composite, &sy);
            }
            s.mark_dirty(rect_of(geo));
        }
        // Menu and settings panel: ordinary chrome, in the scene, so captures see them.
        // Glass fades in with the animation by scaling its tint and edge strength; the luminance
        // ceiling is relaxed by the same factor so it does not pop in at full strength.
        for p in if primary { shell.chrome_draws(size) } else { vec![] } {
            let geo = Rectangle::<i32, Physical>::new((p.dst.x, p.dst.y).into(), (p.dst.w, p.dst.h).into());
            if glass.enabled { blur::backdrop(r, s, &bp, Kind::Chrome, rect_of(geo), chrome_radius, linear, &mut self.phases)?; }
            {
                let mut t = r.bind(&mut s.scene)?;
                let mut f = r.render(&mut t, size, Transform::Normal)?;
                if glass.enabled {
                    let mut g = chrome_glass(&glass);
                    g.corner_radius = shell.dock_radius();
                    g.tint.strength *= p.alpha;
                    g.edge.strength *= p.alpha;
                    let ymax = if glass.chrome.luminance_max > 0.0 { glass.chrome.luminance_max / p.alpha.max(0.05) } else { 0.0 };
                    draw_glass(&mut f, glass_p, &s.chrome.up[0], geo, size, &g, ymax, linear)?;
                    self.phases.surfaces += 1;
                }
                crate::shell::draw_tex_alpha(&mut f, p.tex, p.dst, p.alpha)?;
                let sy = f.finish()?; self.phases.lap(Phase::Composite, &sy);
            }
            s.mark_dirty(rect_of(geo));
        }
        if self.switcher.open {
            switcher::draw(self, r, size, scale, space, origin, shell)?;
            self.phases.lap_cpu(Phase::Switcher);
        }
        let s = self.scratch.as_ref().unwrap();
        let mut f = r.render(fb, size, output.current_transform())?;
        let src = Rectangle::<f64, BufferCoords>::from_size((size.w as f64, size.h as f64).into());
        f.render_texture_from_to(&s.scene, src, full, &[full], &[], Transform::Normal, 1.0, None, &[])?;
        let sy = f.finish()?;
        self.phases.lap(Phase::Blit, &sy);
        wait(r, sy)
    }
}

/// The material under compositor text: the shared `glass` with chrome's dark tint.
pub fn chrome_glass(g: &Glass) -> Glass {
    let mut c = g.clone();
    c.tint = g.chrome.tint.clone();
    c
}

fn rect_of(r: Rectangle<i32, Physical>) -> blur::Rect { (r.loc.x, r.loc.y, r.size.w, r.size.h) }

fn union(a: blur::Rect, b: blur::Rect) -> blur::Rect {
    let (x0, y0) = (a.0.min(b.0), a.1.min(b.1));
    let (x1, y1) = ((a.0 + a.2).max(b.0 + b.2), (a.1 + a.3).max(b.1 + b.3));
    (x0, y0, x1 - x0, y1 - y0)
}

/// Return whether any part of `region` remains uncovered by the supplied opaque rectangles.
pub(crate) fn has_uncovered_area(
    region: Rectangle<i32, Physical>,
    covers: &[Rectangle<i32, Physical>],
) -> bool {
    if region.size.w <= 0 || region.size.h <= 0 {
        return false;
    }
    let x0 = region.loc.x;
    let y0 = region.loc.y;
    let x1 = x0.saturating_add(region.size.w);
    let y1 = y0.saturating_add(region.size.h);
    let mut visible = vec![(x0, y0, x1, y1)];
    for cover in covers {
        let cx0 = cover.loc.x.max(x0);
        let cy0 = cover.loc.y.max(y0);
        let cx1 = cover.loc.x.saturating_add(cover.size.w).min(x1);
        let cy1 = cover.loc.y.saturating_add(cover.size.h).min(y1);
        if cx1 <= cx0 || cy1 <= cy0 {
            continue;
        }
        let mut next = Vec::with_capacity(visible.len().saturating_mul(4));
        for (vx0, vy0, vx1, vy1) in visible {
            let ix0 = vx0.max(cx0);
            let iy0 = vy0.max(cy0);
            let ix1 = vx1.min(cx1);
            let iy1 = vy1.min(cy1);
            if ix0 >= ix1 || iy0 >= iy1 {
                next.push((vx0, vy0, vx1, vy1));
                continue;
            }
            if vy0 < iy0 {
                next.push((vx0, vy0, vx1, iy0));
            }
            if iy1 < vy1 {
                next.push((vx0, iy1, vx1, vy1));
            }
            if vx0 < ix0 {
                next.push((vx0, iy0, ix0, iy1));
            }
            if ix1 < vx1 {
                next.push((ix1, iy0, vx1, iy1));
            }
        }
        visible = next;
        if visible.is_empty() {
            return false;
        }
    }
    true
}

/// Storage for the blur chain: `Abgr2101010` (or fp16) holding sqrt(linear), or plain 8-bit.
/// Without `Capability::_10Bit` (a GLES 2 context) the 10-bit and fp16 choices cannot be had:
/// that is logged, loudly, and the chain is 8-bit.
fn chain_format(r: &GlesRenderer, p: Precision) -> Fourcc {
    let ten = r.capabilities().contains(&Capability::_10Bit);
    match (p, ten) {
        (Precision::Srgb8, _) => Fourcc::Abgr8888,
        (Precision::Rgb10, true) => Fourcc::Abgr2101010,
        (Precision::Fp16, true) => Fourcc::Abgr16161616f,
        (p, false) => {
            tracing::warn!("glass: precision {p:?} needs Capability::_10Bit (GLES 3.0), which this context lacks: the blur chain falls back to 8-bit Abgr8888 holding sqrt(linear). Dark gradients may band");
            eprintln!("aurora-compositor: WARNING: glass precision {p:?} unavailable on this GL context; blur chain is 8-bit");
            Fourcc::Abgr8888
        }
    }
}

pub fn make_tex(r: &mut GlesRenderer, w: i32, h: i32) -> Res<GlesTexture> {
    make_tex_fmt(r, Fourcc::Abgr8888, w, h)
}

/// An offscreen texture. Smithay's `create_buffer` leaves the wrap mode at GL's default, REPEAT, so
/// a blur tap off one edge of the screen would read the opposite edge (the dock, at the bottom, would
/// pick up whatever is at the top). Our own targets are clamped.
pub fn make_tex_fmt(r: &mut GlesRenderer, f: Fourcc, w: i32, h: i32) -> Res<GlesTexture> {
    use smithay::backend::renderer::gles::ffi;
    let tex: GlesTexture = r.create_buffer(f, Size::<i32, BufferCoords>::from((w.max(1), h.max(1))))?;
    let id = tex.tex_id();
    r.with_context(|gl| unsafe {
        gl.BindTexture(ffi::TEXTURE_2D, id);
        gl.TexParameteri(ffi::TEXTURE_2D, ffi::TEXTURE_WRAP_S, ffi::CLAMP_TO_EDGE as i32);
        gl.TexParameteri(ffi::TEXTURE_2D, ffi::TEXTURE_WRAP_T, ffi::CLAMP_TO_EDGE as i32);
        gl.BindTexture(ffi::TEXTURE_2D, 0);
    })?;
    Ok(tex)
}

/// Block this context on `sync` before it goes on.
///
/// Rarely what you want INSIDE the pipeline: consecutive passes and composite
/// steps run on one GL context, which orders them for us, and each of these
/// costs an `eglCreateSync`, an `eglWaitSync` and two `eglMakeCurrent` calls.
/// Counted (`stats::note_wait`) so a test can assert how many a frame does.
pub fn wait(r: &mut GlesRenderer, sync: smithay::backend::renderer::sync::SyncPoint) -> Res<()> {
    crate::stats::note_wait();
    r.wait(&sync)?;
    Ok(())
}

/// A window on its way out: the last picture taken of it, where it was, and when it started
/// leaving.
///
/// `tex` is None until the first frame after the close was asked for -- the entry is created by
/// an input handler, which has no renderer. `gone` is None while the window is still alive and
/// being re-photographed; a client may take its time, or refuse entirely.
pub struct Closing {
    tex: Option<GlesTexture>,
    geo: Rectangle<i32, Physical>,
    gone: Option<crate::shell::motion::Appear>,
}

impl Fx {
    /// The user asked this window to close. From now until it dies, keep a fresh picture of it.
    ///
    /// Re-photographed every frame rather than once, because a client is free to take its time:
    /// one that puts up "save your work?" would otherwise leave behind a photograph of itself
    /// from before the dialog, and fade THAT out when it finally went.
    pub fn note_closing(&mut self, key: &str) {
        self.closing.entry(key.to_string()).or_insert(Closing { tex: None, geo: Rectangle::default(), gone: None });
    }

    /// Windows that have died since the last call start leaving now; ones that never died and
    /// are no longer closing (a client that refused) are forgotten.
    pub fn reap_closing(&mut self, live: &std::collections::HashSet<String>) {
        self.closing.retain(|k, c| {
            match &c.gone {
                // Leaving: keep it until its animation is over.
                Some(a) => crate::shell::motion::window_departure(a.elapsed_ms(), self.theme.motion.mode).is_some(),
                None if live.contains(k) => true,            // still alive, still closing
                // Gone, and we have a picture of it: start the departure.
                None if c.tex.is_some() => {
                    c.gone = Some(crate::shell::motion::Appear::new(crate::shell::motion::CLOSE_MS));
                    true
                }
                // Gone before we ever got a picture. Nothing to animate.
                // Gone before we ever got a picture: a client that quit faster than a frame.
                None => false,
            }
        });
    }

    pub fn is_closing(&self) -> bool {
        !self.closing.is_empty()
    }
}

/// A window's surface elements. `loc` is the logical place of the window's
/// surface origin; the elements are in device pixels at `scale`.
pub fn window_elements(r: &mut GlesRenderer, w: &Window, loc: Point<i32, Logical>, scale: f64) -> Vec<WaylandSurfaceRenderElement<GlesRenderer>> {
    window_elements_alpha(r, w, loc, scale, 1.0)
}

pub fn window_elements_alpha(r: &mut GlesRenderer, w: &Window, loc: Point<i32, Logical>, scale: f64, alpha: f32) -> Vec<WaylandSurfaceRenderElement<GlesRenderer>> {
    use smithay::backend::renderer::element::AsRenderElements;
    w.render_elements(r, loc.to_physical_precise_round(scale), Scale::from(scale), alpha)
}

/// A window's client tree without xdg popups. Popups are composited after server chrome.
pub(crate) fn window_client_elements_alpha(
    r: &mut GlesRenderer,
    w: &Window,
    loc: Point<i32, Logical>,
    scale: f64,
    alpha: f32,
) -> Vec<WaylandSurfaceRenderElement<GlesRenderer>> {
    let Some(toplevel) = w.toplevel() else {
        return window_elements_alpha(r, w, loc, scale, alpha);
    };
    render_elements_from_surface_tree(
        r,
        toplevel.wl_surface(),
        loc.to_physical_precise_round(scale),
        Scale::from(scale),
        alpha,
        smithay::backend::renderer::element::Kind::Unspecified,
    )
}

/// Render the xdg popup trees belonging to one toplevel, preserving Smithay's offsets.
fn popup_elements_alpha(
    r: &mut GlesRenderer,
    w: &Window,
    loc: Point<i32, Logical>,
    scale: f64,
    alpha: f32,
) -> Vec<WaylandSurfaceRenderElement<GlesRenderer>> {
    let Some(toplevel) = w.toplevel() else {
        return Vec::new();
    };
    let base = loc.to_physical_precise_round(scale);
    PopupManager::popups_for_surface(toplevel.wl_surface())
        .flat_map(|(popup, popup_offset)| {
            let offset = (w.geometry().loc + popup_offset - popup.geometry().loc)
                .to_physical_precise_round(scale);
            render_elements_from_surface_tree(
                r,
                popup.wl_surface(),
                base + offset,
                Scale::from(scale),
                alpha,
                smithay::backend::renderer::element::Kind::Unspecified,
            )
        })
        .collect()
}

pub fn draw_elements(
    f: &mut GlesFrame<'_, '_>,
    els: &[WaylandSurfaceRenderElement<GlesRenderer>],
    scale: f64,
) -> Res<()> {
    draw_elements_scaled(f, els, scale, 1.0, None)
}

/// Shrink `r` toward the centre of `about` by `k`. `k == 1.0` leaves it alone.
///
/// About the window's centre rather than each element's own, so a title bar and a client surface
/// that overhangs it move together. Scaling each piece about itself would pull the window apart.
pub fn scale_about(r: Rectangle<i32, Physical>, about: Rectangle<i32, Physical>, k: f32) -> Rectangle<i32, Physical> {
    if (k - 1.0).abs() < 0.0005 {
        return r;
    }
    let cx = about.loc.x as f32 + about.size.w as f32 * 0.5;
    let cy = about.loc.y as f32 + about.size.h as f32 * 0.5;
    let x = cx + (r.loc.x as f32 - cx) * k;
    let y = cy + (r.loc.y as f32 - cy) * k;
    let w = (r.size.w as f32 * k).round().max(1.0);
    let h = (r.size.h as f32 * k).round().max(1.0);
    Rectangle::new((x.round() as i32, y.round() as i32).into(), (w as i32, h as i32).into())
}

/// Draw a window's surfaces, optionally shrunk toward the centre of `about` while it arrives.
///
/// The destination rectangle is chosen here anyway -- `e.geometry()` is only where the element
/// WOULD go -- so an opening animation costs one multiply per element and needs no wrapper
/// element type threaded through the pipeline.
pub fn draw_elements_scaled(f: &mut GlesFrame<'_, '_>, els: &[WaylandSurfaceRenderElement<GlesRenderer>], scale: f64, k: f32, about: Option<Rectangle<i32, Physical>>) -> Res<()> {
    for e in els.iter().rev() {
        let geo = e.geometry(Scale::from(scale));
        let dst = match about {
            Some(a) => scale_about(geo, a, k),
            None => geo,
        };
        e.draw(f, e.src(), dst, &[Rectangle::from_size(dst.size)], &[], None)?;
    }
    Ok(())
}

/// Draw glass over `geo` (device pixels) from a blurred backdrop `blurred`, which may be smaller
/// than the output (the chain is downsampled): the source rectangle is `geo` scaled into it, and the
/// shader is told the OUTPUT size so its rectangle maths stays in output pixels. `lum_max` is the
/// luminance ceiling (0 = none); tint and edge colours go in as LINEAR light.
pub fn draw_glass(f: &mut GlesFrame<'_, '_>, prog: &GlesTexProgram, blurred: &GlesTexture, geo: Rectangle<i32, Physical>, out: Size<i32, Physical>, g: &theme::Glass, lum_max: f32, linear: bool) -> Res<()> {
    draw_glass_glint(f, prog, blurred, geo, out, g, lum_max, linear, (0.0, 0.0), [0.0; 3], 0.0, 1.0)
}

/// Draw glass with an optional soft bloom in rectangle-local device pixels.
fn draw_glass_glint(f: &mut GlesFrame<'_, '_>, prog: &GlesTexProgram, blurred: &GlesTexture, geo: Rectangle<i32, Physical>, out: Size<i32, Physical>, g: &theme::Glass, lum_max: f32, linear: bool, glint_center: (f32, f32), glint_color: [f32; 3], glint_strength: f32, glint_radius: f32) -> Res<()> {
    use smithay::backend::renderer::Texture;
    let ts = blurred.size();
    let (kx, ky) = (ts.w as f64 / out.w as f64, ts.h as f64 / out.h as f64);
    let dst = Rectangle::<i32, Physical>::new((geo.loc.x, geo.loc.y).into(), (geo.size.w, geo.size.h).into());
    let src = Rectangle::<f64, BufferCoords>::new((geo.loc.x as f64 * kx, geo.loc.y as f64 * ky).into(), (geo.size.w as f64 * kx, geo.size.h as f64 * ky).into());
    let (t, e) = (oklab_to_linear(g.tint.oklab), oklab_to_linear(g.edge.oklab));
    let u = [
        Uniform::new("rect", [geo.loc.x as f32, geo.loc.y as f32, geo.size.w as f32, geo.size.h as f32]),
        Uniform::new("texsize", (out.w as f32, out.h as f32)),
        Uniform::new("radius", g.corner_radius),
        Uniform::new("tint", [t[0], t[1], t[2], g.tint.strength]),
        Uniform::new("edge", [e[0], e[1], e[2], g.edge.strength]),
        Uniform::new("edge_width", g.edge.width),
        Uniform::new("lum_max", lum_max),
        Uniform::new("linear", if linear { 1.0f32 } else { 0.0 }),
        Uniform::new("glint_center", glint_center),
        Uniform::new("glint_color", glint_color),
        Uniform::new("glint_strength", glint_strength),
        Uniform::new("glint_radius", glint_radius),
    ];
    let local = Rectangle::<i32, Physical>::from_size(dst.size);
    f.render_texture_from_to(blurred, src, dst, &[local], &[], Transform::Normal, 1.0, Some(prog), &u)?;
    Ok(())
}

/// Whether xkb can compile a keymap for this input config.
fn xkb_accepts(i: &theme::Input) -> bool {
    use smithay::input::keyboard::xkb;
    let ctx = xkb::Context::new(xkb::CONTEXT_NO_FLAGS);
    xkb::Keymap::new_from_names(&ctx, &i.rules, &i.model, &i.layout, &i.variant, (!i.options.is_empty()).then(|| i.options.clone()), xkb::KEYMAP_COMPILE_NO_FLAGS).is_some()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn rect(x: i32, y: i32, w: i32, h: i32) -> Rectangle<i32, Physical> {
        Rectangle::new((x, y).into(), (w, h).into())
    }

    #[test]
    fn opaque_window_coverage_skips_only_fully_covered_panel_regions() {
        let panel = rect(10, 10, 100, 80);
        assert!(!has_uncovered_area(panel, &[rect(0, 0, 140, 120)]));
        assert!(has_uncovered_area(panel, &[rect(10, 10, 50, 80)]));
        assert!(!has_uncovered_area(
            panel,
            &[rect(10, 10, 50, 80), rect(60, 10, 50, 80)]
        ));
        assert!(has_uncovered_area(
            panel,
            &[rect(0, 0, 40, 40), rect(50, 40, 100, 100)]
        ));
        assert!(!has_uncovered_area(
            rect(0, 0, 0, 10),
            &[rect(0, 0, 10, 10)]
        ));
    }

    #[test]
    fn xkb_check_accepts_real_layouts_and_refuses_invented_ones() {
        let mut i = theme::Input::default();
        i.layout = "us".into();
        assert!(xkb_accepts(&i));
        i.layout = "no-such-layout-zz".into();
        assert!(!xkb_accepts(&i));
    }

    #[test]
    fn settings_edits_reach_the_file_and_a_bad_keymap_is_never_written() {
        let dir = std::env::temp_dir().join(format!("aurora-fx-edit-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(dir.join(THEME_FILE), "# kept\n[dock]\nedge = \"bottom\" # where\n").unwrap();
        let mut fx = Fx::new(Some(dir.clone()));
        fx.apply_edits(&[edit::Edit::s("dock", "edge", "left")]).unwrap();
        let text = std::fs::read_to_string(dir.join(THEME_FILE)).unwrap();
        assert!(text.contains("# kept") && text.contains("edge = \"left\" # where"), "{text}");
        let err = fx.apply_edits(&[edit::Edit::s("input", "layout", "no-such-layout-zz")]).unwrap_err();
        assert!(err.contains("nothing was written"), "{err}");
        assert_eq!(std::fs::read_to_string(dir.join(THEME_FILE)).unwrap(), text, "the file is untouched");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn without_a_theme_directory_edits_apply_to_the_session_only() {
        let mut fx = Fx::new(None);
        let msg = fx.apply_edits(&[edit::Edit::n("output", "scale", 2.0)]).unwrap();
        assert!(msg.contains("session"), "{msg}");
        assert_eq!(fx.theme.output.scale, 2.0);
    }
}

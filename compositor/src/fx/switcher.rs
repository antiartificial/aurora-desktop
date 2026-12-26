//! The window switcher: key handling (Alt-Tab and friends), card layout (grid,
//! Flip 3D-style stack) and drawing live window textures as perspective cards.

use std::{
    collections::HashSet,
    time::{Duration, Instant},
};

use smithay::{
    backend::{
        input::KeyState,
        renderer::{Bind, Color32F, Frame, Renderer, Texture, gles::{GlesRenderer, Uniform, GlesTexture}},
    },
    desktop::{Space, Window},
    utils::IsAlive,
    input::keyboard::{FilterResult, Keycode, keysyms as k},
    utils::{Buffer as BufferCoords, Physical, Rectangle, SERIAL_COUNTER, Size, Transform},
};

use super::{Fx, Res, blur, draw_elements, make_tex, theme::{Layout, oklab_to_srgb}, wait, window_elements};
use crate::Aurora;

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Act { Open, Next, Prev, Close, Commit }

#[derive(Default)]
pub struct Switcher {
    pub open: bool,
    pub order: Vec<Window>, // most recently used first
    pub sel: usize,
    /// The card under the pointer. Unlike `sel`, this never changes its stack rank.
    pub hover: Option<usize>,
    pub entered_at: Option<Instant>,
    pub closing_at: Option<Instant>,
    pub closing_from: Vec<Pose>,
    pub closing_ranks: Vec<usize>,
    pub pose_from: Vec<Pose>,
    pub pose_at: Option<Instant>,
    pub last_poses: Vec<Pose>,
    swallowed: HashSet<u32>,
    pending: Option<Act>,
}

impl Switcher {
    /// Decide, for one key event, whether the focused client sees it. Alt+Tab
    /// opens and advances; while open every key goes to the switcher. A
    /// release is swallowed iff its press was, so no client sees half a key.
    /// Alt's own release is forwarded (the client saw Alt go down) and commits.
    fn filter(&mut self, code: Keycode, st: KeyState, alt: bool, sym: u32) -> FilterResult<()> {
        let code = code.raw();
        if st == KeyState::Released {
            if self.swallowed.remove(&code) { return FilterResult::Intercept(()); }
            if self.open && matches!(sym, k::KEY_Alt_L | k::KEY_Alt_R) { self.pending = Some(Act::Commit); }
            return FilterResult::Forward;
        }
        let act = match sym {
            k::KEY_Tab if alt || self.open => Some(Act::Next),
            k::KEY_ISO_Left_Tab if alt || self.open => Some(Act::Prev),
            k::KEY_Right | k::KEY_Down if self.open => Some(Act::Next),
            k::KEY_Left | k::KEY_Up if self.open => Some(Act::Prev),
            k::KEY_Escape if self.open => Some(Act::Close),
            k::KEY_Return | k::KEY_KP_Enter if self.open => Some(Act::Commit),
            _ => None,
        };
        let act = match act { Some(Act::Next) if !self.open => Some(Act::Open), a => a };
        if act.is_none() && !self.open { return FilterResult::Forward; }
        if matches!(sym, k::KEY_Alt_L | k::KEY_Alt_R) { return FilterResult::Forward; }
        self.swallowed.insert(code);
        self.pending = act;
        FilterResult::Intercept(())
    }
}

impl Aurora {
    /// Keyboard path when no trusted overlay is up: through the switcher filter.
    pub fn switcher_key(&mut self, code: Keycode, state: KeyState, time: smithay::backend::input::InputTime) {
        let kb = self.seat.get_keyboard().unwrap();
        kb.input::<(), _>(self, code, state, SERIAL_COUNTER.next_serial(), time, |st, mods, h| {
            if state == KeyState::Pressed {
                st.last_keysym = Some(smithay::input::keyboard::xkb::keysym_get_name(h.modified_sym()));
                // Super+Space: the keyboard way to the launcher, same as the System menu's row.
                if mods.logo && h.modified_sym().raw() == k::KEY_space {
                    st.shell.open_launcher();
                    return FilterResult::Intercept(());
                }
            }
            st.fx.switcher.filter(code, state, mods.alt, h.modified_sym().raw())
        });
        if let Some(a) = self.fx.switcher.pending.take() { self.switch(a); }
    }

    pub(crate) fn switch(&mut self, a: Act) {
        let n = self.space.elements().len();
        let sw = &mut self.fx.switcher;
        match a {
            Act::Open if n > 0 => {
                sw.order = self.space.elements().rev().cloned().collect();
                sw.sel = 1.min(n - 1);
                sw.hover = None;
                sw.entered_at = Some(Instant::now());
                sw.closing_at = None;
                sw.closing_from.clear();
                sw.closing_ranks.clear();
                sw.pose_from.clear();
                sw.pose_at = None;
                sw.last_poses.clear();
                sw.open = true;
                tracing::info!("switcher: open, cards={n}");
            }
            Act::Next if sw.open && sw.closing_at.is_none() => {
                let i = (sw.sel + 1) % sw.order.len().max(1);
                self.select_switcher_card(i);
            }
            Act::Prev if sw.open && sw.closing_at.is_none() => {
                let i = (sw.sel + sw.order.len().max(1) - 1) % sw.order.len().max(1);
                self.select_switcher_card(i);
            }
            Act::Close if sw.open && sw.closing_at.is_none() => {
                self.begin_switcher_exit(false);
                tracing::info!("switcher: closed");
            }
            Act::Commit if sw.open && sw.closing_at.is_none() => {
                let selected = sw.hover.unwrap_or(sw.sel);
                let w = sw.order.get(selected).cloned();
                tracing::info!("switcher: commit, selected={selected}");
                if let Some(w) = w.filter(|w| w.alive()) {
                    self.focus_window(&w);
                }
                self.begin_switcher_exit(true);
            }
            _ => {}
        }
    }

    pub fn focus_window(&mut self, w: &Window) {
        self.space.raise_element(w, true);
        self.focus_and_activate(w);
    }

    fn begin_switcher_exit(&mut self, committed: bool) {
        let order = self.fx.switcher.order.clone();
        let selected = if committed {
            self.fx.switcher.hover.unwrap_or(self.fx.switcher.sel)
        } else {
            self.fx.switcher.sel
        };
        let from = if self.fx.switcher.pose_at.is_some()
            && self.fx.switcher.pose_from.len() == order.len()
        {
            let t = eased(self.fx.switcher.pose_at.unwrap(), TWEEN);
            let (sizes, screen) = self.switcher_dimensions();
            let (_, target) = layout_with_hover(
                self.fx.theme.switcher.layout,
                self.fx.theme.switcher.flip_angle_deg,
                self.fx.switcher.sel,
                self.fx.switcher.hover,
                &sizes,
                screen,
            );
            target
                .iter()
                .enumerate()
                .map(|(i, p)| tween_pose(self.fx.switcher.pose_from[i], *p, t))
                .collect()
        } else {
            self.fx.switcher.last_poses.clone()
        };
        let mut desktop: Vec<_> = self.space.elements().rev().cloned().collect();
        if committed {
            if let Some(selected) = order.get(selected).filter(|w| w.alive()) {
                if let Some(i) = desktop.iter().position(|w| w == selected) {
                    let selected = desktop.remove(i);
                    desktop.insert(0, selected);
                }
            }
        }
        let ranks: Vec<usize> = order
            .iter()
            .map(|w| {
                desktop
                    .iter()
                    .position(|d| d == w)
                    .unwrap_or(usize::MAX / 2)
            })
            .collect();
        let mut from = from;
        if committed && selected < from.len() {
            from[selected].rank = 0;
            from[selected].sel = true;
        }
        let sw = &mut self.fx.switcher;
        sw.closing_from = from;
        sw.closing_ranks = ranks;
        sw.sel = selected;
        sw.hover = None;
        sw.closing_at = Some(Instant::now());
        sw.entered_at = None;
        sw.pose_at = None;
    }

    pub(crate) fn switcher_dimensions(&self) -> (Vec<(f32, f32)>, (f32, f32)) {
        let scale = self.output_scale();
        let out = self.output_physical();
        let sizes = self
            .fx
            .switcher
            .order
            .iter()
            .map(|w| {
                let s: smithay::utils::Size<i32, Physical> =
                    w.geometry().size.to_physical_precise_round(scale);
                let frame_h = self
                    .space
                    .elements()
                    .position(|candidate| candidate == w)
                    .and_then(|i| self.shell.deco_draw(i))
                    .map_or(0, |d| d.dst.h);
                (s.w.max(1) as f32, (s.h.max(1) + frame_h).max(1) as f32)
            })
            .collect();
        (sizes, (out.w as f32, out.h as f32))
    }

    pub fn select_switcher_card(&mut self, index: usize) {
        let current = &self.fx.switcher;
        if !current.open
            || current.closing_at.is_some()
            || index >= current.order.len()
            || current.sel == index
        {
            return;
        }
        let from = if current.pose_at.is_some() && current.pose_from.len() == current.order.len() {
            let t = eased(current.pose_at.unwrap(), TWEEN);
            let (sizes, screen) = self.switcher_dimensions();
            let (_, target) = layout_with_hover(
                self.fx.theme.switcher.layout,
                self.fx.theme.switcher.flip_angle_deg,
                current.sel,
                current.hover,
                &sizes,
                screen,
            );
            target
                .iter()
                .enumerate()
                .map(|(i, p)| tween_pose(current.pose_from[i], *p, t))
                .collect()
        } else {
            current.last_poses.clone()
        };
        let sw = &mut self.fx.switcher;
        sw.pose_from = from;
        sw.pose_at = Some(Instant::now());
        sw.hover = None;
        sw.sel = index;
    }

    pub fn hover_switcher_card(&mut self, index: Option<usize>) {
        let current = &self.fx.switcher;
        let hover = index.filter(|&i| i < current.order.len());
        if !current.open || current.closing_at.is_some() || current.hover == hover {
            return;
        }
        let (sizes, screen) = self.switcher_dimensions();
        let (_, target) = layout_with_hover(
            self.fx.theme.switcher.layout,
            self.fx.theme.switcher.flip_angle_deg,
            current.sel,
            hover,
            &sizes,
            screen,
        );
        let from = if current.last_poses.len() == current.order.len() {
            current.last_poses.clone()
        } else {
            target
        };
        let sw = &mut self.fx.switcher;
        sw.pose_from = from;
        sw.pose_at = Some(Instant::now());
        sw.hover = hover;
    }
}

#[derive(Clone, Copy, Debug)]
pub struct Pose { pub c: [f32; 3], pub theta: f32, pub rank: usize, pub sel: bool, pub shade: f32 }

fn tween_pose(a: Pose, b: Pose, t: f32) -> Pose {
    Pose {
        c: [
            a.c[0] + (b.c[0] - a.c[0]) * t,
            a.c[1] + (b.c[1] - a.c[1]) * t,
            a.c[2] + (b.c[2] - a.c[2]) * t,
        ],
        theta: a.theta + (b.theta - a.theta) * t,
        rank: if t < 0.5 { a.rank } else { b.rank },
        sel: if t < 0.5 { a.sel } else { b.sel },
        shade: a.shade + (b.shade - a.shade) * t,
    }
}

fn eased(start: Instant, duration: Duration) -> f32 {
    let t = (start.elapsed().as_secs_f32() / duration.as_secs_f32()).clamp(0.0, 1.0);
    1.0 - (1.0 - t).powi(3)
}

pub(super) const TWEEN: Duration = Duration::from_millis(300);

/// Card poses. World units are texture pixels; the eye is at the origin
/// looking down +z with focal length `f`; a card of size s at depth z
/// appears `s * f / z` pixels wide. Returns (focal, poses in `sizes` order).
pub fn layout(l: Layout, angle_deg: f32, sel: usize, sizes: &[(f32, f32)], (sw, sh): (f32, f32)) -> (f32, Vec<Pose>) {
    let f = sw;
    let n = sizes.len();
    let at = |sx: f32, sy: f32, s: f32| [sx / s, sy / s, f / s]; // screen-space centre (from screen centre) at scale s
    let poses = match l {
        Layout::Grid => {
            let cols = (n as f32).sqrt().ceil().max(1.0) as usize;
            let rows = n.div_ceil(cols);
            let (mx, my) = (sw * 0.08, sh * 0.10);
            let (cw, ch) = ((sw - 2.0 * mx) / cols as f32, (sh - 2.0 * my) / rows as f32);
            sizes.iter().enumerate().map(|(i, &(w, h))| {
                let (r, c) = (i / cols, i % cols);
                let in_row = if r == rows - 1 { n - r * cols } else { cols };
                let x0 = mx + (cols - in_row) as f32 * cw / 2.0;
                let s = (cw * 0.88 / w).min(ch * 0.88 / h).min(1.0);
                Pose { c: at(x0 + (c as f32 + 0.5) * cw - sw / 2.0, my + (r as f32 + 0.5) * ch - sh / 2.0, s), theta: 0.0, rank: i, sel: i == sel, shade: 1.0 }
            }).collect()
        }
        Layout::Flip => sizes
            .iter()
            .enumerate()
            .map(|(i, &(w, h))| {
                let rank = (i + n - sel) % n;
                let s0 = (sh * 0.68 / h).min(sw * 0.62 / w).min(1.0);
                let z = f / s0 * (1.0 + 0.22 * rank as f32);
                // The deck recedes from the lower-right toward the upper-left, leaving
                // the selected/front card at the lower-right end of the diagonal.
                let (sx, sy) = (
                    0.18 * sw - rank as f32 * 0.065 * sw,
                    0.14 * sh - rank as f32 * 0.045 * sh,
                );
                let is_selected = rank == 0;
                Pose {
                    c: [sx * z / f, sy * z / f, z],
                    // The selected card hinges flat toward the viewer; the rest of the stack
                    // keeps the classic oblique Aero deck angle.
                    theta: if is_selected {
                        0.0
                    } else {
                        angle_deg.to_radians()
                    },
                    rank,
                    sel: is_selected,
                    shade: (1.0 - 0.10 * rank as f32).max(0.45),
                }
            })
            .collect(),
    };
    (f, poses)
}

/// Apply pointer focus without changing the card's position or depth in the deck.
/// Flip 3D's pointer focus is a distinct state from cycling to the front card.
pub fn layout_with_hover(
    l: Layout,
    angle_deg: f32,
    sel: usize,
    hover: Option<usize>,
    sizes: &[(f32, f32)],
    screen: (f32, f32),
) -> (f32, Vec<Pose>) {
    let (focal, mut poses) = layout(l, angle_deg, sel, sizes, screen);
    let Some(i) = hover.filter(|&i| i < poses.len()) else {
        return (focal, poses);
    };
    for pose in &mut poses {
        pose.sel = false;
    }
    if l == Layout::Flip {
        if let Some(front_i) = poses.iter().position(|p| p.rank == 0) {
            if front_i != i {
                poses[front_i].theta = angle_deg.to_radians();
            }
        }
        poses[i].theta = 0.0;
    }
    poses[i].sel = true;
    (focal, poses)
}

/// Find the frontmost card under a physical output point. The flip layout's
/// cards are yawed in perspective, so use their projected horizontal extent.
#[allow(dead_code)]
pub fn hit_test(
    l: Layout,
    angle_deg: f32,
    sel: usize,
    sizes: &[(f32, f32)],
    screen: (f32, f32),
    point: (f32, f32),
) -> Option<usize> {
    let (focal, poses) = layout(l, angle_deg, sel, sizes, screen);
    let (sx, sy) = screen;
    let mut hits: Vec<(usize, usize)> = poses
        .iter()
        .enumerate()
        .filter_map(|(i, p)| {
            let z = p.c[2].max(1.0);
            let scale = focal / z;
            let cx = sx * 0.5 + p.c[0] * scale;
            let cy = sy * 0.5 + p.c[1] * scale;
            let (w, h) = sizes[i];
            let half_w = (w * scale * p.theta.cos().abs() * 0.5).max(16.0);
            let half_h = (h * scale * 0.5).max(16.0);
            (point.0 >= cx - half_w
                && point.0 <= cx + half_w
                && point.1 >= cy - half_h
                && point.1 <= cy + half_h)
                .then_some((p.rank, i))
        })
        .collect();
    hits.sort_by_key(|&(rank, _)| rank);
    hits.first().map(|&(_, i)| i)
}

/// Hit-test the current animated card positions using un-hovered card angles for their
/// clickable width. Pointer focus changes the rendered yaw; feeding that yaw back into hit
/// testing makes the same pointer position alternately enter and leave the narrowing card.
pub fn hit_test_poses(
    poses: &[Pose],
    hit_shapes: &[Pose],
    sizes: &[(f32, f32)],
    focal: f32,
    screen: (f32, f32),
    point: (f32, f32),
) -> Option<usize> {
    let (sx, sy) = screen;
    let mut hits = Vec::new();
    for (i, p) in poses.iter().enumerate() {
        let z = p.c[2].max(1.0);
        let scale = focal / z;
        let cx = sx * 0.5 + p.c[0] * scale;
        let cy = sy * 0.5 + p.c[1] * scale;
        let (w, h) = sizes[i];
        let hit_theta = hit_shapes.get(i).map_or(p.theta, |shape| shape.theta);
        let half_w = (w * scale * hit_theta.cos().abs() * 0.5).max(16.0);
        let half_h = (h * scale * 0.5).max(16.0);
        if point.0 >= cx - half_w
            && point.0 <= cx + half_w
            && point.1 >= cy - half_h
            && point.1 <= cy + half_h
        {
            hits.push((p.rank, i));
        }
    }
    hits.sort_by_key(|&(rank, _)| rank);
    hits.first().map(|&(_, i)| i)
}

/// Draw the switcher over the finished scene: blurred, dimmed backdrop, then
/// one live card per window, far to near.
pub fn draw(
    fx: &mut Fx,
    r: &mut GlesRenderer,
    size: Size<i32, Physical>,
    scale: f64,
    space: &Space<Window>,
    origin: smithay::utils::Point<i32, Physical>,
    shell: &crate::shell::Shell,
) -> Res<()> {
    fx.switcher.order.retain(|w| w.alive());
    if fx.switcher.order.is_empty() { fx.switcher.open = false; return Ok(()); }
    fx.switcher.sel = fx.switcher.sel.min(fx.switcher.order.len() - 1);
    let (theme, progs, linear) = (fx.theme.clone(), fx.progs.clone(), fx.linear());
    let [Some(down), Some(up), Some(glass_p), Some(card), _, Some(down0)] = &progs else { return Err("shaders missing".into()) };
    let full = Rectangle::<i32, Physical>::from_size(size);
    let s = fx.scratch.as_mut().unwrap();
    // The backdrop is chrome glass over the whole screen: blurred from the quarter copy, with the
    // chrome ceiling and tint, then dimmed.
    let radius = theme.glass.chrome.blur_radius * scale as f32;
    blur::backdrop(r, s, &blur::Progs { down0, down, up }, blur::Kind::Chrome, (0, 0, size.w, size.h), radius, linear, &mut fx.phases)?;
    let order = fx.switcher.order.clone();
    let mut sizes = vec![];
    let mut chrome = Vec::with_capacity(order.len());
    for (i, w) in order.iter().enumerate() {
        let space_index = space
            .elements()
            .position(|candidate| candidate == w)
            .unwrap_or(usize::MAX);
        let deco = (space_index != usize::MAX)
            .then(|| shell.deco_draw(space_index))
            .flatten();
        let frame_h = deco.as_ref().map_or(0, |d| d.dst.h);
        let g: Size<i32, Physical> = w.geometry().size.to_physical_precise_round(scale);
        let card_size = (g.w.max(1), g.h.max(1) + frame_h);
        sizes.push(card_size);
        chrome.push(deco.map(|d| (d.tex, d.dst, frame_h)));
        if fx.cards.len() <= i {
            fx.cards.push(make_tex(r, 1, 1)?);
        }
        let ts = fx.cards[i].size();
        if (ts.w, ts.h) != card_size {
            fx.cards[i] = make_tex(r, card_size.0, card_size.1)?;
        }
        let els = window_elements(
            r,
            w,
            smithay::utils::Point::<i32, smithay::utils::Logical>::from((0, frame_h))
                - w.geometry().loc,
            scale,
        );
        let csz: Size<i32, Physical> = card_size.into();
        let mut t = r.bind(&mut fx.cards[i])?;
        let mut f = r.render(&mut t, csz, Transform::Normal)?;
        f.clear(
            Color32F::new(0.0, 0.0, 0.0, 0.0),
            &[Rectangle::from_size(csz)],
        )?;
        if let Some((tex, dst, _)) = chrome[i] {
            crate::shell::draw_tex(
                &mut f,
                tex,
                crate::shell::layout::Rect {
                    x: 0,
                    y: 0,
                    w: dst.w.min(csz.w),
                    h: dst.h,
                },
            )?;
        }
        draw_elements(&mut f, &els, scale)?;
        let sy = f.finish()?; wait(r, sy)?;
    }
    let fsizes: Vec<(f32, f32)> = sizes.iter().map(|&(w, h)| (w as f32, h as f32)).collect();
    let (focal, gallery) = layout_with_hover(
        theme.switcher.layout,
        theme.switcher.flip_angle_deg,
        fx.switcher.sel,
        fx.switcher.hover,
        &fsizes,
        (size.w as f32, size.h as f32),
    );
    let desktop: Vec<Pose> = order
        .iter()
        .enumerate()
        .map(|(i, w)| {
            let rect = space
                .element_geometry(w)
                .map(|g| crate::scale::rect_to_physical(g, scale));
            let rect =
                rect.unwrap_or_else(|| Rectangle::from_size((sizes[i].0, sizes[i].1).into()));
            let frame_h = chrome[i].map_or(0, |(_, _, h)| h);
            let cx = rect.loc.x as f32 + rect.size.w as f32 * 0.5 - origin.x as f32;
            let cy = rect.loc.y as f32 + rect.size.h as f32 * 0.5
                - origin.y as f32
                - frame_h as f32 * 0.5;
            Pose {
                c: [cx - size.w as f32 * 0.5, cy - size.h as f32 * 0.5, focal],
                theta: 0.0,
                rank: i,
                sel: false,
                shade: 1.0,
            }
        })
        .collect();
    let (poses, visibility) = if let Some(start) = fx.switcher.closing_at {
        let t = eased(start, TWEEN);
        let target: Vec<Pose> = desktop
            .iter()
            .enumerate()
            .map(|(i, p)| Pose {
                rank: fx.switcher.closing_ranks.get(i).copied().unwrap_or(p.rank),
                sel: i == fx.switcher.sel,
                ..*p
            })
            .collect();
        let from = &fx.switcher.closing_from;
        let poses: Vec<_> = target
            .iter()
            .enumerate()
            .map(|(i, p)| tween_pose(from.get(i).copied().unwrap_or(gallery[i]), *p, t))
            .collect();
        if t >= 1.0 {
            fx.switcher.open = false;
            fx.switcher.closing_at = None;
        }
        (poses, 1.0 - t)
    } else if let Some(start) = fx.switcher.entered_at {
        let t = eased(start, TWEEN);
        if start.elapsed() >= TWEEN {
            fx.switcher.entered_at = None;
        }
        (
            gallery
                .iter()
                .enumerate()
                .map(|(i, p)| tween_pose(desktop[i], *p, t))
                .collect(),
            t,
        )
    } else if let Some(start) = fx.switcher.pose_at {
        let t = eased(start, TWEEN);
        if start.elapsed() >= TWEEN {
            fx.switcher.pose_at = None;
            fx.switcher.pose_from.clear();
        }
        (
            gallery
                .iter()
                .enumerate()
                .map(|(i, p)| {
                    tween_pose(fx.switcher.pose_from.get(i).copied().unwrap_or(*p), *p, t)
                })
                .collect(),
            1.0,
        )
    } else {
        (gallery, 1.0)
    };
    fx.switcher.last_poses = poses.clone();
    let mut idx: Vec<usize> = (0..poses.len()).collect();
    idx.sort_by_key(|&i| std::cmp::Reverse(poses[i].rank));
    let accent = oklab_to_srgb(theme.switcher.accent);
    let s = fx.scratch.as_mut().unwrap();
    let mut t = r.bind(&mut s.scene)?;
    let mut f = r.render(&mut t, size, Transform::Normal)?;
    let mut g = super::chrome_glass(&theme.glass);
    g.corner_radius = 0.0;
    g.edge.strength = 0.0;
    super::draw_glass(
        &mut f,
        glass_p,
        &s.chrome.up[0],
        full,
        size,
        &g,
        theme.glass.chrome.luminance_max,
        linear,
    )?;
    f.draw_solid(
        full,
        &[full],
        Color32F::new(0.0, 0.0, 0.0, theme.switcher.backdrop_dim * visibility),
    )?;
    for i in idx {
        let (p, (w, h)) = (poses[i], sizes[i]);
        let tex: &GlesTexture = &fx.cards[i];
        let src = Rectangle::<f64, BufferCoords>::from_size((w as f64, h as f64).into());
        let u = [
            Uniform::new("screen", (size.w as f32, size.h as f32)),
            Uniform::new("pose", [p.c[0], p.c[1], p.c[2], p.theta]),
            Uniform::new("csize", (w as f32, h as f32)),
            Uniform::new("focal", focal),
            Uniform::new("shade", p.shade),
            Uniform::new("sel", if p.sel { 1.0f32 } else { 0.0 }),
            Uniform::new("accent", accent),
        ];
        f.render_texture_from_to(tex, src, full, &[full], &[], Transform::Normal, 1.0, Some(card), &u)?;
    }
    let sy = f.finish()?;
    wait(r, sy)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn layout_has_one_pose_per_window_and_unique_ranks() {
        for n in 1..=9usize {
            for l in [Layout::Grid, Layout::Flip] {
                let sizes = vec![(600.0, 400.0); n];
                let (_, p) = layout(l, 40.0, n / 2, &sizes, (1280.0, 800.0));
                assert_eq!(p.len(), n);
                let mut r: Vec<_> = p.iter().map(|p| p.rank).collect();
                r.sort();
                assert_eq!(r, (0..n).collect::<Vec<_>>());
                assert_eq!(p.iter().filter(|p| p.sel).count(), 1);
            }
        }
    }

    #[test]
    fn flip_pointer_focus_hinges_in_place_without_reordering_the_deck() {
        let sizes = vec![(600.0, 400.0); 5];
        let angle = 42.0;
        let (_, before) = layout(Layout::Flip, angle, 0, &sizes, (1280.0, 800.0));
        let (_, focused) =
            layout_with_hover(Layout::Flip, angle, 0, Some(3), &sizes, (1280.0, 800.0));

        assert_eq!(focused.len(), before.len());
        for (i, (from, to)) in before.iter().zip(&focused).enumerate() {
            assert_eq!(
                to.rank, from.rank,
                "pointer focus changed card {i}'s deck rank"
            );
            assert_eq!(to.c, from.c, "pointer focus moved card {i} in the deck");
            assert_eq!(
                to.shade, from.shade,
                "pointer focus changed card {i}'s depth shade"
            );
            assert_eq!(to.sel, i == 3, "only the card under the pointer is focused");
        }
        assert!(
            focused[3].theta.abs() < f32::EPSILON,
            "hovered card should hinge face-on"
        );
        assert!(
            (focused[0].theta - angle.to_radians()).abs() < f32::EPSILON,
            "original front card should return to the deck angle"
        );
        assert_eq!(
            focused[0].rank, 0,
            "pointer focus must not promote the hovered card"
        );
    }

    #[test]
    fn grid_cards_stay_on_screen_and_do_not_overlap() {
        let sizes = vec![(900.0, 600.0); 5];
        let (f, p) = layout(Layout::Grid, 0.0, 0, &sizes, (1280.0, 800.0));
        let rects: Vec<[f32; 4]> = p.iter().map(|p| { let s = f / p.c[2]; let (w, h) = (900.0 * s, 600.0 * s); let (cx, cy) = (p.c[0] * s, p.c[1] * s); [cx - w / 2.0, cy - h / 2.0, cx + w / 2.0, cy + h / 2.0] }).collect();
        for (i, a) in rects.iter().enumerate() {
            assert!(a[0] >= -640.0 && a[2] <= 640.0 && a[1] >= -400.0 && a[3] <= 400.0, "{a:?}");
            for b in &rects[i + 1..] { assert!(a[2] <= b[0] + 0.5 || b[2] <= a[0] + 0.5 || a[3] <= b[1] + 0.5 || b[3] <= a[1] + 0.5, "{a:?} {b:?}"); }
        }
    }
}

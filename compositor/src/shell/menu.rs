//! The menu primitive: a glass popup of items, drawn by the compositor.
//!
//! A `Menu` is data (entries) plus geometry in LOGICAL units; it knows nothing
//! about GL. `Menu::layout` measures labels with `text.rs`, `Menu::draw`
//! rasterises into a `Canvas` at device pixels, and the shell turns that canvas
//! into a glass panel the same way it does for the dock. Input is `hit`
//! (pointer), `key` (keyboard) and `activate`; each yields an `Action`, and the
//! owner runs it. Entries: items (enabled or disabled, optionally checked and
//! annotated), headers and separators.

use super::motion::Appear;
use crate::{
    fx::edit::Edit,
    text::{FontSpec, TextSystem},
    trusted::draw::Canvas,
};

/// What choosing an item does. Menu and settings panel share it; `Aurora::run_action` runs it.
#[derive(Clone, Debug, PartialEq)]
pub enum Action {
    /// Write these settings to the theme file.
    Edit(Vec<Edit>),
    /// Open the in-compositor video wallpaper chooser at its default folder.
    ChooseWallpaperVideo,
    /// Open the in-compositor video wallpaper chooser at the supplied home-relative directory.
    BrowseWallpaperVideo(std::path::PathBuf),
    /// Store the selected video file and enable video wallpaper mode.
    UseWallpaperVideo(std::path::PathBuf),
    OpenTerminal,
    /// Start Atlas, the file explorer built on aurora::ui.
    OpenAtlas,
    /// Launch one host desktop entry as a session process (outside app-domain isolation).
    LaunchHostApp {
        argv: Vec<String>,
        working_dir: Option<std::path::PathBuf>,
        run_in_terminal: bool,
    },
    /// Start the launcher's picker (`aurora open --pick`).
    OpenLauncher,
    OpenSettings,
    WindowSwitcher,
    CloseSettings,
    /// A dock click chose a verb: run `verb` of app `app` (names exactly as the manifest has them).
    RunVerb {
        app: String,
        verb: String,
    },
    /// Change one observed hostname in the app-scoped operator network profile.
    SetNetworkHost {
        domain: String,
        host: String,
        blocked: bool,
    },
    /// Bring these windows (surface ids, bottom to top) to the front and focus the topmost; a window
    /// hidden by Show Desktop is brought back first.
    RaiseWindows(Vec<String>),
    /// Return these windows to a centered, usable size; an empty list means every window.
    RecoverWindows(Vec<String>),
    /// Ask these windows to close (`xdg_toplevel.close`): a request the client may refuse, not a kill.
    CloseWindows(Vec<String>),
    /// Hide every window, or, if they are already hidden, bring them back.
    ShowDesktop,
    /// Start another window of a windowed app (the dock item's own click).
    NewWindow(String),
    /// Rescan the host session's freedesktop application catalog.
    RefreshHostApps,
    /// Ask the session controller to refresh the Aurora app catalog under its live lifetime policy.
    RefreshAuroraApps,
}

/// How loud a tag is. Effect classes map onto it: read is plain, write is
/// caution, destructive and external are danger (and carry `!!` as well, so
/// the class never rests on colour alone; it is also how `aurora open` marks them).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Tone {
    Plain,
    Caution,
    Danger,
}

impl Tone {
    fn rgb(self, text: [u8; 3]) -> [u8; 3] {
        match self {
            Tone::Plain => text,
            Tone::Caution => [244, 196, 92],
            Tone::Danger => [255, 128, 116],
        }
    }
}

#[derive(Clone, Debug, PartialEq)]
pub enum Entry {
    Item { label: String, action: Action, enabled: bool, checked: bool, note: Option<String>, tag: Option<(String, Tone)> },
    Header(String),
    Section(String),
    Separator,
}

impl Entry {
    pub fn item(label: &str, action: Action) -> Entry {
        Entry::Item { label: label.into(), action, enabled: true, checked: false, note: None, tag: None }
    }
    pub fn checked(mut self, on: bool) -> Entry {
        if let Entry::Item { checked, .. } = &mut self {
            *checked = on;
        }
        self
    }
    pub fn note(mut self, n: &str) -> Entry {
        if let Entry::Item { note, .. } = &mut self {
            *note = Some(n.into());
        }
        self
    }
    /// A short bold label at the row's right edge, after the note.
    pub fn tag(mut self, text: &str, tone: Tone) -> Entry {
        if let Entry::Item { tag, .. } = &mut self {
            *tag = Some((text.into(), tone));
        }
        self
    }
    /// Disabled, with the reason shown where a note would be.
    pub fn disabled(mut self, why: &str) -> Entry {
        if let Entry::Item { enabled, note, .. } = &mut self {
            *enabled = false;
            *note = Some(why.into());
        }
        self
    }
    fn selectable(&self) -> bool {
        matches!(self, Entry::Item { enabled: true, .. })
    }
}

/// A logical rectangle, relative to the menu's top-left.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct Rt {
    pub x: f32,
    pub y: f32,
    pub w: f32,
    pub h: f32,
}

impl Rt {
    pub fn contains(&self, x: f32, y: f32) -> bool {
        x >= self.x && y >= self.y && x < self.x + self.w && y < self.y + self.h
    }
}

/// Everything drawing needs from the theme.
#[derive(Clone, Debug)]
pub struct Style {
    pub font: f32,
    pub scale: f64,
    pub text: [u8; 3],
    pub hover: [u8; 3],
    pub hover_strength: f32,
    pub glass_on: bool,
    pub radius: f32,
}

pub struct Menu {
    pub entries: Vec<Entry>,
    /// Index into `entries` of the highlighted (hovered or keyboard-selected) item.
    pub hover: Option<usize>,
    /// Top-left in logical output coordinates, after fitting to the output.
    pub origin: (f32, f32),
    /// The corner nearest the pointer: the animation grows from here.
    pub anchor: (f32, f32),
    pub rows: Vec<Rt>,
    pub size: (f32, f32),
    /// Full content height before the viewport is clamped to the output.
    content_h: f32,
    viewport_h: f32,
    row_h: f32,
    collapsed: std::collections::HashSet<String>,
    last_wheel: Option<std::time::Instant>,
    wheel_burst: f32,
    last_wheel_direction: i8,
    /// Vertical offset within a tall menu, in logical pixels.
    scroll_y: f32,
    /// Pointer position and direction for continuous edge scrolling. The frame loop advances it;
    /// pointer motion only updates or clears this target.
    edge_scroll: Option<(f32, f32, i8)>,
    edge_scroll_tick: Option<std::time::Instant>,
    pub appear: Appear,
    pub logged: bool,
}

const PAD: f32 = 6.0;
const MIN_W: f32 = 190.0;
const MAX_W: f32 = 520.0;

/// Keep menu text inside its measured column. Binary search over Unicode scalar values so long
/// manifest labels do not make popup layout or drawing scale with every candidate prefix.
fn ellipsize(text: &mut TextSystem, value: &str, spec: &FontSpec, scale: f64, max: f32) -> String {
    if max <= 0.0 {
        return String::new();
    }
    if text.string_width(value, spec, scale) <= max {
        return value.to_string();
    }
    if text.string_width("…", spec, scale) > max {
        return String::new();
    }
    let chars: Vec<char> = value.chars().collect();
    let mut lo = 0usize;
    let mut hi = chars.len();
    while lo < hi {
        let keep = (lo + hi + 1) / 2;
        let mut candidate: String = chars[..keep].iter().collect();
        candidate.push('…');
        if text.string_width(&candidate, spec, scale) <= max {
            lo = keep;
        } else {
            hi = keep - 1;
        }
    }
    let mut shown: String = chars[..lo].iter().collect();
    shown.push('…');
    shown
}

impl Menu {
    pub fn new(entries: Vec<Entry>) -> Menu {
        Menu {
            entries,
            hover: None,
            origin: (0.0, 0.0),
            anchor: (0.0, 0.0),
            rows: vec![],
            size: (0.0, 0.0),
            content_h: 0.0,
            viewport_h: 0.0,
            row_h: 0.0,
            collapsed: std::collections::HashSet::new(),
            last_wheel: None,
            wheel_burst: 0.0,
            last_wheel_direction: 0,
            scroll_y: 0.0,
            edge_scroll: None,
            edge_scroll_tick: None,
            appear: Appear::new(super::motion::MENU_MS),
            logged: false,
        }
    }

    fn item_h(font: f32) -> f32 {
        (font * 1.9).round()
    }

    /// Measure and place the menu so its corner is at `at` (the pointer),
    /// flipped to the other side of the pointer where it would leave the
    /// output, and finally clamped inside it. `out` is the output in logical units.
    pub fn layout(&mut self, text: &mut TextSystem, font: f32, scale: f64, at: (f32, f32), out: (f32, f32)) {
        let spec = FontSpec::new(font);
        let hdr = FontSpec::new(font * 0.85);
        let note_spec = FontSpec::new(font * 0.85);
        let ih = Self::item_h(font);
        let gutter = (font * 1.5).round();
        let mut label_w = 0.0f32;
        let mut note_w = 0.0f32;
        let mut tag_w = 0.0f32;
        let tag_spec = FontSpec::new(font * 0.85).bold();
        for e in &self.entries {
            match e {
                Entry::Item { label, note, tag, .. } => {
                    if let Some((t, _)) = tag {
                        tag_w = tag_w.max(text.string_width(t, &tag_spec, scale));
                    }
                    label_w = label_w.max(text.string_width(label, &spec, scale));
                    if let Some(n) = note {
                        note_w = note_w.max(text.string_width(n, &note_spec, scale));
                    }
                }
                Entry::Header(h) | Entry::Section(h) => {
                    label_w = label_w.max(text.string_width(h, &hdr, scale) - gutter)
                }
                Entry::Separator => {}
            }
        }
        let gap = if note_w > 0.0 { 28.0 } else { 0.0 };
        let tag_col = if tag_w > 0.0 { tag_w + 20.0 } else { 0.0 };
        let preferred_w = (PAD * 2.0 + gutter + label_w + gap + note_w + tag_col + 14.0)
            .ceil()
            .max(MIN_W);
        let w = preferred_w.min(out.0.max(1.0)).min(MAX_W);
        let mut y = PAD;
        self.row_h = ih;
        self.viewport_h = out.1.max(1.0);
        self.rows.clear();
        let mut hidden = false;
        for e in &self.entries {
            if matches!(e, Entry::Section(_) | Entry::Header(_)) {
                hidden = false;
            }
            if let Entry::Section(label) = e {
                hidden = self.collapsed.contains(label);
            }
            let h = match e {
                Entry::Item { .. } => ih,
                Entry::Header(_) | Entry::Section(_) => (ih * 0.8).round(),
                Entry::Separator => 9.0,
            };
            let h = if hidden && !matches!(e, Entry::Section(_) | Entry::Header(_)) {
                0.0
            } else {
                h
            };
            self.rows.push(Rt {
                x: PAD,
                y,
                w: (w - 2.0 * PAD).max(0.0),
                h,
            });
            y += h;
        }
        let content_h = y + PAD;
        self.content_h = content_h;
        self.size = (w, content_h.min(out.1.max(1.0)));
        self.scroll_y = self.scroll_y.clamp(0.0, (content_h - self.size.1).max(0.0));
        let h = self.size.1;
        let w = self.size.0;
        let flip_x = at.0 + w > out.0;
        let flip_y = at.1 + h > out.1;
        let x = if flip_x { at.0 - w } else { at.0 };
        let y = if flip_y { at.1 - h } else { at.1 };
        self.origin = (x.clamp(0.0, (out.0 - w).max(0.0)), y.clamp(0.0, (out.1 - h).max(0.0)));
        self.anchor = (if flip_x { self.origin.0 + w } else { self.origin.0 }, if flip_y { self.origin.1 + h } else { self.origin.1 });
    }

    /// Toggle a category heading under the pointer and reflow its rows in place.
    pub fn toggle_section(&mut self, x: f32, y: f32) -> bool {
        if x < 0.0 || x >= self.size.0 || y < 0.0 || y >= self.size.1 {
            return false;
        }
        let cy = y + self.scroll_y;
        let Some(i) = self.rows.iter().enumerate().position(|(i, r)| {
            r.contains(x, cy) && matches!(self.entries.get(i), Some(Entry::Section(_)))
        }) else {
            return false;
        };
        let Entry::Section(label) = self.entries[i].clone() else {
            return false;
        };
        if !self.collapsed.remove(&label) {
            self.collapsed.insert(label);
        }
        let mut hidden = false;
        let mut y = PAD;
        for (entry, row) in self.entries.iter().zip(self.rows.iter_mut()) {
            if matches!(entry, Entry::Section(_) | Entry::Header(_)) {
                hidden = false;
            }
            if let Entry::Section(section) = entry {
                hidden = self.collapsed.contains(section);
            }
            let full_h = match entry {
                Entry::Item { .. } => self.row_h,
                Entry::Header(_) | Entry::Section(_) => (self.row_h * 0.8).round(),
                Entry::Separator => 9.0,
            };
            row.y = y;
            row.h = if hidden && !matches!(entry, Entry::Section(_) | Entry::Header(_)) {
                0.0
            } else {
                full_h
            };
            y += row.h;
        }
        self.content_h = y + PAD;
        self.size.1 = self.content_h.min(self.viewport_h);
        self.scroll_y = self
            .scroll_y
            .clamp(0.0, (self.content_h - self.size.1).max(0.0));
        // A category may have owned the keyboard selection before it was collapsed. Do not leave
        // Return armed on an action that no longer exists in the visible menu.
        if let Some(i) = self.hover {
            if self.rows.get(i).is_none_or(|row| row.h <= 0.0)
                || !self.entries.get(i).is_some_and(Entry::selectable)
            {
                self.hover = None;
            }
        }
        true
    }

    /// The selectable item under a point, relative to the menu's top-left.
    pub fn hit(&self, x: f32, y: f32) -> Option<usize> {
        if x < 0.0 || x >= self.size.0 || y < 0.0 || y >= self.size.1 {
            return None;
        }
        let content_y = y + self.scroll_y;
        self.rows
            .iter()
            .position(|r| r.contains(x, content_y))
            .filter(|&i| self.entries[i].selectable())
    }

    /// Scroll a tall menu by a logical-pixel delta. Positive moves toward later entries.
    pub fn scroll_by(&mut self, delta: f32) -> bool {
        let next = (self.scroll_y + delta).clamp(0.0, (self.content_h - self.size.1).max(0.0));
        if (next - self.scroll_y).abs() < 0.01 {
            return false;
        }
        self.scroll_y = next;
        true
    }

    /// Apply a bounded acceleration when wheel notches arrive in a rapid burst.
    pub fn wheel_delta(&mut self, delta: f32, enabled: bool) -> f32 {
        if !enabled || delta == 0.0 {
            self.last_wheel = None;
            self.wheel_burst = 0.0;
            self.last_wheel_direction = 0;
            return delta;
        }
        let now = std::time::Instant::now();
        let direction = if delta > 0.0 { 1 } else { -1 };
        if self
            .last_wheel
            .is_some_and(|last| now.duration_since(last).as_millis() < 260)
            && self.last_wheel_direction == direction
        {
            self.wheel_burst = (self.wheel_burst + 1.0).min(10.0);
        } else {
            self.wheel_burst = 0.0;
        }
        self.last_wheel = Some(now);
        self.last_wheel_direction = direction;
        let factor = 1.0 + 0.12 * self.wheel_burst.powf(1.35);
        delta * factor.min(3.8)
    }

    /// Track a pointer in the menu's edge zones. Scrolling is advanced by `tick_edge_scroll`
    /// so it continues while the pointer remains still.
    pub fn track_edge_scroll(&mut self, pointer: Option<(f32, f32)>) {
        const EDGE: f32 = 28.0;
        let max_scroll = (self.content_h - self.size.1).max(0.0);
        let next = if max_scroll <= 0.0 {
            None
        } else if let Some((x, y)) = pointer.filter(|(_, y)| *y >= 0.0 && *y < self.size.1) {
            if y < EDGE && self.scroll_y > 0.0 {
                Some((x, y, -1))
            } else if y > self.size.1 - EDGE && self.scroll_y < max_scroll {
                Some((x, y, 1))
            } else {
                None
            }
        } else {
            None
        };
        let direction_changed = self.edge_scroll.map(|(_, _, d)| d) != next.map(|(_, _, d)| d);
        self.edge_scroll = next;
        if next.is_none() {
            self.edge_scroll_tick = None;
        } else if direction_changed || self.edge_scroll_tick.is_none() {
            self.edge_scroll_tick = Some(std::time::Instant::now());
        }
    }

    /// Advance edge scrolling at a speed based on how close the pointer is to the edge.
    pub fn tick_edge_scroll(&mut self) -> bool {
        const EDGE: f32 = 28.0;
        let Some((x, y, direction)) = self.edge_scroll else {
            return false;
        };
        let now = std::time::Instant::now();
        let Some(last) = self.edge_scroll_tick.replace(now) else {
            return false;
        };
        let dt = now.duration_since(last).as_secs_f32().clamp(0.0, 0.05);
        let proximity = if direction < 0 {
            1.0 - (y / EDGE).clamp(0.0, 1.0)
        } else {
            1.0 - ((self.size.1 - y) / EDGE).clamp(0.0, 1.0)
        };
        let speed = 48.0 + 900.0 * proximity * proximity;
        let changed = self.scroll_by(direction as f32 * speed * dt);
        if changed {
            self.hover = self.hit(x, y);
        } else {
            self.edge_scroll = None;
            self.edge_scroll_tick = None;
        }
        changed
    }

    pub fn action_at(&self, i: usize) -> Option<Action> {
        match self.entries.get(i) {
            Some(Entry::Item { action, enabled: true, .. }) => Some(action.clone()),
            _ => None,
        }
    }

    pub fn activate(&self) -> Option<Action> {
        self.hover.and_then(|i| self.action_at(i))
    }

    /// Move the highlight to the next selectable item in direction `dir`
    /// (+1 / -1), wrapping. With nothing highlighted, Down takes the first and Up the last.
    pub fn step(&mut self, dir: i32) {
        let n = self.entries.len() as i32;
        let mut i = match (self.hover, dir) {
            (Some(i), _) => i as i32,
            (None, d) if d > 0 => -1,
            _ => n,
        };
        for _ in 0..n {
            i = (i + dir).rem_euclid(n);
            if self.entries[i as usize].selectable() {
                self.hover = Some(i as usize);
                let row = self.rows[i as usize];
                if row.y < self.scroll_y {
                    self.scroll_y = row.y;
                } else if row.y + row.h > self.scroll_y + self.size.1 {
                    self.scroll_y = (row.y + row.h - self.size.1)
                        .clamp(0.0, (self.content_h - self.size.1).max(0.0));
                }
                return;
            }
        }
    }

    pub fn key(&mut self, sym: u32) -> KeyOut {
        use smithay::input::keyboard::keysyms as k;
        match sym {
            k::KEY_Escape => KeyOut::Close,
            k::KEY_Down => {
                self.step(1);
                KeyOut::Handled
            }
            k::KEY_Up => {
                self.step(-1);
                KeyOut::Handled
            }
            k::KEY_Return | k::KEY_KP_Enter | k::KEY_space => self.activate().map_or(KeyOut::Handled, KeyOut::Act),
            _ => KeyOut::Handled,
        }
    }

    /// Rasterise at device pixels. Returns the canvas and the display list's
    /// text, as `(label, device x, device y, device width)`, which the log shows
    /// and tests compare against decoded pixels.
    pub fn draw(&self, text: &mut TextSystem, st: &Style) -> (Canvas, Vec<(String, i32, i32, i32)>) {
        let s = st.scale;
        let d = |v: f32| (v as f64 * s).round() as i32;
        let (cw, ch) = ((self.size.0 as f64 * s).ceil() as usize, (self.size.1 as f64 * s).ceil() as usize);
        let mut c = Canvas::new(cw.max(1), ch.max(1), [0, 0, 0, 0]);
        if !st.glass_on {
            c.round_rect(0, 0, cw as i32, ch as i32, st.radius * s as f32, [18, 20, 30, 235]);
        }
        let spec = FontSpec::new(st.font);
        let small = FontSpec::new(st.font * 0.85);
        let tag_spec = FontSpec::new(st.font * 0.85).bold();
        let (m, sm) = (text.metrics(&spec), text.metrics(&small));
        let gutter = (st.font * 1.5).round();
        let t = st.text;
        let mut placed = vec![];
        for (i, (e, source)) in self.entries.iter().zip(&self.rows).enumerate() {
            if source.y + source.h <= self.scroll_y || source.y >= self.scroll_y + self.size.1 {
                continue;
            }
            let r = Rt {
                x: source.x,
                y: source.y - self.scroll_y,
                w: source.w,
                h: source.h,
            };
            match e {
                Entry::Separator => {
                    c.over_rect(d(r.x + 6.0), d(r.y + r.h / 2.0), d(r.w - 12.0).max(1), (s.round() as i32).max(1), [t[0], t[1], t[2], 60]);
                }
                Entry::Header(h) | Entry::Section(h) => {
                    let y = r.y + (r.h - (sm.ascent + sm.descent)) / 2.0;
                    let (label, alpha) = if let Entry::Section(section) = e {
                        (
                            format!(
                                "{}  {}",
                                if self.collapsed.contains(section) {
                                    "▸"
                                } else {
                                    "▾"
                                },
                                section
                            ),
                            210,
                        )
                    } else {
                        (h.clone(), 140)
                    };
                    let shown = ellipsize(text, &label, &small, s, (r.w - 16.0).max(0.0));
                    text.draw(
                        &mut c,
                        r.x + 8.0,
                        y,
                        &shown,
                        &small,
                        [t[0], t[1], t[2], alpha],
                        s,
                    );
                }
                Entry::Item { label, enabled, checked, note, tag, .. } => {
                    if self.hover == Some(i) && *enabled {
                        let hv = st.hover;
                        c.round_rect(d(r.x), d(r.y), d(r.w), d(r.h), 6.0 * s as f32, [hv[0], hv[1], hv[2], (st.hover_strength * 255.0) as u8]);
                    }
                    let a = if *enabled { 255 } else { 110 };
                    if *checked {
                        let dot = (st.font * 0.42).round().max(4.0);
                        c.round_rect(d(r.x + 10.0), d(r.y + (r.h - dot) / 2.0), d(dot), d(dot), d(dot) as f32 / 2.0, [t[0], t[1], t[2], a]);
                    }
                    let (lx, ly) = (
                        r.x + gutter + 4.0,
                        r.y + (r.h - (m.ascent + m.descent)) / 2.0,
                    );
                    let ny = r.y + (r.h - (sm.ascent + sm.descent)) / 2.0;
                    let mut right = r.x + r.w - 8.0;
                    if let Some((tg, tone)) = tag {
                        // Reserve enough room for full security effect tags ("!! destructive",
                        // "effect unknown") while still bounding adversarial long strings.
                        let shown =
                            ellipsize(text, tg, &tag_spec, s, (right - lx).min(140.0).max(0.0));
                        let tw = text.string_width(&shown, &tag_spec, s);
                        let col = tone.rgb(t);
                        text.draw(
                            &mut c,
                            right - tw,
                            ny,
                            &shown,
                            &tag_spec,
                            [col[0], col[1], col[2], if *enabled { 255 } else { 110 }],
                            s,
                        );
                        placed.push((shown, d(right - tw), d(ny), (tw as f64 * s).round() as i32));
                        right -= tw + 12.0;
                    }
                    if let Some(n) = note {
                        let note_room = ((right - lx) * 0.42).min(128.0).max(0.0);
                        let shown = ellipsize(text, n, &small, s, note_room);
                        let nw = text.string_width(&shown, &small, s);
                        text.draw(
                            &mut c,
                            right - nw,
                            ny,
                            &shown,
                            &small,
                            [t[0], t[1], t[2], if *enabled { 150 } else { 95 }],
                            s,
                        );
                        right -= nw + 12.0;
                    }
                    let shown = ellipsize(text, label, &spec, s, (right - lx).max(0.0));
                    let lw = text.string_width(&shown, &spec, s);
                    text.draw(&mut c, lx, ly, &shown, &spec, [t[0], t[1], t[2], a], s);
                    placed.push((shown, d(lx), d(ly), (lw as f64 * s).round() as i32));
                }
            }
        }
        // A compact chevron at the viewport edge makes hidden rows discoverable without
        // consuming a menu row or covering an action.
        let cue = [t[0], t[1], t[2], 180];
        if self.scroll_y > 0.0 {
            let x = (cw as i32 - d(16.0)).max(1);
            for (n, width) in [1, 5, 9].into_iter().enumerate() {
                c.over_rect(x + (9 - width) / 2, d(4.0) + n as i32 * 2, width, 1, cue);
            }
        }
        if self.scroll_y + self.size.1 < self.content_h {
            let x = (cw as i32 - d(16.0)).max(1);
            for (n, width) in [9, 5, 1].into_iter().enumerate() {
                c.over_rect(
                    x + (9 - width) / 2,
                    ch as i32 - d(5.0) + n as i32 * 2,
                    width,
                    1,
                    cue,
                );
            }
        }
        (c, placed)
    }
}

pub enum KeyOut {
    Handled,
    Close,
    Act(Action),
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sample() -> Menu {
        let mut m = Menu::new(vec![
            Entry::Header("Background".into()),
            Entry::item("Shader", Action::OpenSettings),
            Entry::item("Image", Action::OpenSettings).disabled("no image set"),
            Entry::Separator,
            Entry::item("Gradient", Action::OpenTerminal).checked(true),
        ]);
        let mut t = TextSystem::new("", "");
        m.layout(&mut t, 14.0, 1.0, (10.0, 10.0), (800.0, 600.0));
        m
    }

    #[test]
    fn keyboard_skips_headers_separators_and_disabled_items_and_wraps() {
        let mut m = sample();
        m.step(1);
        assert_eq!(m.hover, Some(1));
        m.step(1);
        assert_eq!(m.hover, Some(4), "Image is disabled, the separator is not an item");
        m.step(1);
        assert_eq!(m.hover, Some(1), "wraps past the end and the header");
        m.step(-1);
        assert_eq!(m.hover, Some(4));
        m.hover = None;
        m.step(-1);
        assert_eq!(m.hover, Some(4), "Up from nothing takes the last item");
    }

    #[test]
    fn disabled_items_cannot_be_hit_or_activated() {
        let mut m = sample();
        let r = m.rows[2];
        assert_eq!(m.hit(r.x + 3.0, r.y + 3.0), None);
        assert_eq!(m.action_at(2), None);
        m.hover = Some(2);
        assert_eq!(m.activate(), None);
        let r = m.rows[1];
        assert_eq!(m.hit(r.x + 3.0, r.y + 3.0), Some(1));
    }

    #[test]
    fn collapsing_a_category_clears_selection_of_its_hidden_action() {
        let mut m = Menu::new(vec![
            Entry::Section("Applications".into()),
            Entry::item("Atlas", Action::OpenSettings),
            Entry::Section("Utilities".into()),
            Entry::item("Terminal", Action::OpenTerminal),
        ]);
        let mut t = TextSystem::new("", "");
        m.layout(&mut t, 14.0, 1.0, (10.0, 10.0), (800.0, 600.0));
        m.hover = Some(1);
        let header = m.rows[0];
        assert!(m.toggle_section(header.x + 4.0, header.y + 4.0));
        assert_eq!(
            m.hover, None,
            "hidden action cannot retain keyboard selection"
        );
        assert!(
            m.activate().is_none(),
            "Return cannot activate a collapsed app"
        );
    }

    #[test]
    fn the_menu_flips_and_clamps_to_stay_inside_the_output() {
        let mut m = sample();
        let mut t = TextSystem::new("", "");
        let (w, h) = m.size;
        m.layout(&mut t, 14.0, 1.0, (795.0, 595.0), (800.0, 600.0));
        assert_eq!(m.origin, (795.0 - w, 595.0 - h), "opens up and to the left of the pointer");
        assert_eq!(m.anchor, (795.0, 595.0));
        m.layout(&mut t, 14.0, 1.0, (100.0, 50.0), (800.0, 600.0));
        assert_eq!((m.origin, m.anchor), ((100.0, 50.0), (100.0, 50.0)));
        m.layout(&mut t, 14.0, 1.0, (5.0, 5.0), (100.0, 80.0));
        assert!(m.origin.0 >= 0.0 && m.origin.1 >= 0.0 && m.origin.0 + w <= 100.0 + w);
    }

    #[test]
    fn escape_closes_and_return_activates_the_highlight() {
        use smithay::input::keyboard::keysyms as k;
        let mut m = sample();
        assert!(matches!(m.key(k::KEY_Return), KeyOut::Handled), "nothing highlighted: nothing to do");
        m.key(k::KEY_Down);
        assert!(matches!(m.key(k::KEY_Return), KeyOut::Act(Action::OpenSettings)));
        assert!(matches!(m.key(k::KEY_Escape), KeyOut::Close));
    }

    #[test]
    fn security_effect_tags_are_not_truncated_when_drawn() {
        let mut m = Menu::new(vec![
            Entry::Header("Lumen".into()),
            Entry::item("purge@v1", Action::OpenSettings).tag("!! destructive", Tone::Danger).note("Erase the original"),
            Entry::item("send@v1", Action::OpenSettings).tag("!! external", Tone::Danger).note("Send over network"),
            Entry::item("mystery@v1", Action::OpenSettings).tag("effect unknown", Tone::Caution),
        ]);
        let mut t = TextSystem::new("", "");
        m.layout(&mut t, 14.0, 1.0, (10.0, 10.0), (1280.0, 800.0));
        let st = Style { scale: 1.0, font: 14.0, text: [240, 240, 240], hover: [240, 240, 240], hover_strength: 0.2, glass_on: true, radius: 10.0 };
        let (_, placed) = m.draw(&mut t, &st);
        let texts: Vec<&str> = placed.iter().map(|p| p.0.as_str()).collect();
        for want in ["!! destructive", "!! external", "effect unknown"] {
            assert!(texts.contains(&want), "tag {want:?} was truncated: {texts:?}");
        }
    }
}

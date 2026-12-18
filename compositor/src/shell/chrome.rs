//! The shell's popups: the desktop menu and the settings panel. Both are
//! ordinary compositor chrome like the dock: textures drawn into the scene
//! (so they are in captures), with glass behind them. They are NOT the trusted
//! overlay, which is drawn after captures are served.

use smithay::{
    backend::{
        allocator::Fourcc,
        renderer::{ImportMem, gles::{GlesRenderer, GlesTexture}},
    },
    utils::{Buffer as BufferCoords, Physical, Size},
};
use std::{
    fs,
    path::{Path, PathBuf},
};

use super::{
    ChromeDraw, Press, Res, SettingsState, Shell,
    layout::Rect,
    apps::{Status, display_name, display_text},
    menu::{Action, Entry, KeyOut as MenuKey, Menu, Style, Tone},
    motion::{Appear, PANEL_MS},
    resolve_terminal,
    settings::{self, Ctx, HotKind},
};
use crate::{
    fx::{
        edit::{Edit, Val},
        theme::{BgMode, DockEdge, oklab_to_u8},
    },
    trusted::draw::Canvas,
};

type Out = (i32, i32);

fn d(v: f32, s: f64) -> i32 {
    (v as f64 * s).round() as i32
}

/// The effect class as shown to a person before they choose. The classes are
/// the manifest's (`read`, `write`, `destructive`, `external`); destructive and
/// external carry the same `!!` mark `aurora open` prints, because they are the
/// ones the controller holds for approval. Anything unrecognised is shown as
/// received (cleaned) and treated as dangerous: an unknown effect is not a safe one.
fn effect_tag(effect: &str) -> (String, Tone) {
    use crate::trusted::socket::effect as e;
    match effect {
        e::READ => (e::READ.into(), Tone::Plain),
        e::WRITE => (e::WRITE.into(), Tone::Caution),
        e::DESTRUCTIVE | e::EXTERNAL => (format!("!! {effect}"), Tone::Danger),
        "" => ("effect unknown".into(), Tone::Caution),
        other => (format!("!! {}", display_name(other)), Tone::Danger),
    }
}

/// How much of the panel's title band must stay on screen, logical pixels.
const ON_SCREEN: f64 = 140.0;

/// Where the settings panel goes. The single source of truth: `settings_rect`
/// hit-tests with it, `chrome_draws` draws with it, and `prepare_settings`
/// logs it. It used to be computed twice, and a dragged panel then drew in one
/// place and logged another.
///
/// `pos` is the dragged top-left in LOGICAL units, or `None` for centred.
/// `size` and the result are device pixels. Clamping happens here, at read
/// time rather than at drag time, so a resize or a scale change cannot strand
/// a panel that was legally placed before it: the title band is the only way
/// to move the panel, so the invariant is that the band stays reachable.
fn place_settings(pos: Option<(f64, f64)>, size: (i32, i32), drag_h: f32, out: Out, s: f64) -> Rect {
    let (w, h) = size;
    let (x, y) = match pos {
        Some((lx, ly)) => ((lx * s).round() as i32, (ly * s).round() as i32),
        None => ((out.0 - w) / 2, ((out.1 - h) / 2).max(0)),
    };
    let on = (ON_SCREEN * s).round() as i32;
    let band = (drag_h as f64 * s).round() as i32;
    Rect {
        x: x.clamp((on - w).min(0), (out.0 - on).max(0)),
        y: y.clamp(0, (out.1 - band).max(0)),
        w,
        h,
    }
}

impl Shell {
    fn style(&self) -> Style {
        Style {
            font: self.font.size,
            scale: self.scale,
            text: oklab_to_u8(self.dock.text_oklab),
            hover: oklab_to_u8(self.dock.hover_oklab),
            hover_strength: self.dock.hover_strength,
            glass_on: self.glass_on,
            radius: self.glass_radius,
        }
    }

    pub fn menu_rect(&self) -> Option<Rect> {
        let m = self.menu.as_ref()?;
        let s = self.scale;
        Some(Rect { x: d(m.origin.0, s), y: d(m.origin.1, s), w: (m.size.0 as f64 * s).ceil() as i32, h: (m.size.1 as f64 * s).ceil() as i32 })
    }

    pub fn settings_rect(&self, out: Out) -> Option<Rect> {
        let st = self.settings.as_ref()?;
        let s = self.scale;
        let (w, h) = ((st.built.size.0.max(settings::WIDTH) as f64 * s).ceil() as i32, (st.built.size.1 as f64 * s).ceil() as i32);
        Some(place_settings(st.pos, (w, h), st.built.drag_h, out, s))
    }

    // ---- opening ---------------------------------------------------------------

    /// Open the desktop menu with its corner at `at` (logical coordinates).
    pub fn open_menu(&mut self, at: (f64, f64), out: Out, windows: usize) {
        let term = resolve_terminal(&self.dock.terminal);
        let mut e = vec![];
        // System: what this desktop itself can start. Binaries are resolved at startup, so a row
        // whose binary is missing says so here instead of failing on the click.
        e.push(Entry::Header("System".into()));
        e.push(match &self.atlas_bin {
            Some(a) => {
                let name = std::path::Path::new(a).file_name().and_then(|s| s.to_str()).unwrap_or(a);
                Entry::item("Atlas", Action::OpenAtlas).note(name)
            }
            None => Entry::item("Atlas", Action::OpenAtlas).disabled("atlas not found"),
        });
        e.push(match &term {
            Some(t) => Entry::item("New Terminal", Action::OpenTerminal).note(t),
            None => Entry::item("New Terminal", Action::OpenTerminal).disabled("no terminal found"),
        });
        e.push(match &self.inventory_bin {
            Some(_) => Entry::item("Launcher\u{2026}", Action::OpenLauncher).note("Super+Space"),
            None => Entry::item("Launcher\u{2026}", Action::OpenLauncher).disabled("launcher not found"),
        });
        e.push(Entry::Separator);
        e.push(Entry::item("Settings\u{2026}", Action::OpenSettings));
        e.push(if windows > 0 { Entry::item("Window Switcher", Action::WindowSwitcher).note("Alt+Tab") } else { Entry::item("Window Switcher", Action::WindowSwitcher).disabled("no windows") });
        e.push(self.desktop_entry(windows));
        e.push(if windows > 0 {
            Entry::item(
                "Recover All Window Sizes",
                Action::RecoverWindows(Vec::new()),
            )
        } else {
            Entry::item(
                "Recover All Window Sizes",
                Action::RecoverWindows(Vec::new()),
            )
            .disabled("no windows")
        });
        e.push(Entry::Separator);
        e.push(Entry::Header("Background".into()));
        for (m, key, label) in [(BgMode::Shader, "shader", "Shader"), (BgMode::Image, "image", "Image"), (BgMode::Gradient, "gradient", "Gradient"), (BgMode::Solid, "solid", "Solid colour")] {
            let it = Entry::item(label, Action::Edit(vec![Edit::s("background", "mode", key)])).checked(self.bg.mode == m);
            e.push(if m == BgMode::Image && self.bg.image.is_empty() { it.disabled("no image set") } else { it });
        }
        e.push(Entry::Separator);
        let (next, name) = match self.dock.edge {
            DockEdge::Bottom => ("left", "Left"),
            DockEdge::Left => ("top", "Top"),
            DockEdge::Top => ("right", "Right"),
            DockEdge::Right => ("bottom", "Bottom"),
        };
        e.push(Entry::item(&format!("Move Dock to {name}"), Action::Edit(vec![Edit::s("dock", "edge", next)])));
        let on = self.dock.enabled;
        e.push(Entry::item(if on { "Hide Dock" } else { "Show Dock" }, Action::Edit(vec![Edit::new("dock", "enabled", Val::Bool(!on))])));
        // The Deskbar floats over windows, so a way to put it away has to be one right-click from the desktop.
        e.push(Entry::item(if self.deskbar_enabled { "Hide Deskbar" } else { "Show Deskbar" }, Action::Edit(vec![Edit::new("deskbar", "enabled", Val::Bool(!self.deskbar_enabled))])));
        self.open_entries(e, (at.0 as f32, at.1 as f32), out);
        tracing::info!("menu: open at {:.0},{:.0}", at.0, at.1);
    }

    /// Lay out and show a menu of `e` with its corner at `at` (logical). Every popup goes through here.
    fn open_entries(&mut self, e: Vec<Entry>, at: (f32, f32), out: Out) {
        self.applications_menu_pending = None;
        self.applications_menu_redraw_requested = false;
        let mut m = Menu::new(e);
        let s = self.scale as f32;
        let font = self.font.size;
        m.layout(&mut self.text, font, self.scale, at, (out.0 as f32 / s, out.1 as f32 / s));
        self.menu_seq += 1;
        tracing::info!("menu: open ({} entries); ease-out cubic, {} ms", m.entries.len(), super::motion::MENU_MS);
        self.menu = Some(m);
        self.menu_tex = None;
    }

    /// Show a scrollable chooser for video files under HOME. A supplied directory is
    /// canonicalized and kept below that root, so symlinked folders cannot escape it.
    pub fn open_wallpaper_video_picker(&mut self, requested: Option<PathBuf>, out: Out) {
        let home = std::env::var_os("HOME")
            .map(PathBuf::from)
            .and_then(|p| fs::canonicalize(p).ok())
            .filter(|p| p.is_dir());
        let Some(home) = home else {
            let entries = vec![
                Entry::Header("Video wallpaper".into()),
                Entry::item("Home folder is unavailable", Action::ChooseWallpaperVideo)
                    .disabled("Set HOME for this compositor session, then reopen Settings."),
            ];
            let at = self.wallpaper_picker_origin(out);
            return self.open_entries(entries, at, out);
        };

        let initial = || {
            [home.join("Downloads"), home.join("Videos"), home.clone()]
                .into_iter()
                .find(|p| p.is_dir())
                .unwrap_or_else(|| home.clone())
        };
        let dir = requested
            .and_then(|p| fs::canonicalize(p).ok())
            .filter(|p| p.starts_with(&home) && p.is_dir())
            .unwrap_or_else(initial);
        let entries = wallpaper_video_entries(&home, &dir);
        let at = self.wallpaper_picker_origin(out);
        self.open_entries(entries, at, out);
    }

    fn wallpaper_picker_origin(&self, out: Out) -> (f32, f32) {
        let s = self.scale.max(0.01) as f32;
        (out.0 as f32 / s * 0.5, out.1 as f32 / s * 0.5)
    }

    /// Show Desktop, or what undoes it. Named for what the next click does, so the two states never read alike.
    pub fn desktop_entry(&self, windows: usize) -> Entry {
        if !self.hidden.is_empty() {
            Entry::item("Restore Windows", Action::ShowDesktop).note(&format!("{} hidden", self.hidden.len()))
        } else if windows > 0 {
            Entry::item("Show Desktop", Action::ShowDesktop)
        } else {
            Entry::item("Show Desktop", Action::ShowDesktop).disabled("no windows")
        }
    }

    /// The rows that act on windows that exist: Bring to Front and Close, for exactly the windows `ids` names
    /// (one window, or all of an app's), the count in the label so a confirm shows what it will act on.
    pub fn window_entries(&self, ids: &[String]) -> Vec<Entry> {
        let n = ids.len();
        let close = if n == 1 {
            "Close".to_string()
        } else {
            format!("Close All ({n})")
        };
        vec![
            Entry::item("Bring to Front", Action::RaiseWindows(ids.to_vec())),
            Entry::item(
                "Restore Size & Position",
                Action::RecoverWindows(ids.to_vec()),
            ),
            Entry::item(&close, Action::CloseWindows(ids.to_vec())),
        ]
    }

    /// A menu on one window or one app of the Deskbar: a header naming it, then its window rows, then Show Desktop.
    pub fn open_window_menu(&mut self, title: &str, ids: Vec<String>, at: (f32, f32), out: Out) {
        let mut e = vec![Entry::Header(display_name(title))];
        e.extend(self.window_entries(&ids));
        e.push(Entry::Separator);
        e.push(self.desktop_entry(1));
        self.open_entries(e, at, out);
    }

    /// Operator actions for one host observed through a sandbox's network proxy.
    pub fn open_network_host_menu(
        &mut self,
        domain: &str,
        host: &str,
        blocked: bool,
        at: (f32, f32),
        out: Out,
    ) {
        let action = !blocked;
        let label = if blocked {
            "Unblock for this app"
        } else {
            "Block for this app"
        };
        let mut entries = vec![Entry::Header(display_name(host))];
        entries.push(
            Entry::item(
                label,
                Action::SetNetworkHost {
                    domain: domain.to_string(),
                    host: host.to_string(),
                    blocked: action,
                },
            )
            .note("all windows"),
        );
        self.open_entries(entries, at, out);
    }

    /// The Deskbar's Applications menu. It lists only manifest-backed windowed
    /// apps, which the controller can launch in their own domains. File actions
    /// remain in the full launcher, where the person can choose an input file.
    pub fn open_applications_menu(&mut self, at: (f32, f32), out: Out) {
        let mut entries = vec![Entry::Header("Applications".into())];
        let refresh_note = self.app_refresh_summary.as_deref().unwrap_or(
            "Safe updates/removals apply with no live windows; grant-widening changes need consent",
        );
        entries
            .push(Entry::item("Refresh Aurora apps", Action::RefreshAuroraApps).note(refresh_note));
        entries.push(Entry::Separator);
        let terminal_available = resolve_terminal(&self.dock.terminal).is_some();
        let apps = self.registry.apps.clone();
        let mut shown = std::collections::HashSet::new();

        let categories = self.registry.categories.clone();
        for category in categories {
            let members: Vec<_> = apps
                .iter()
                .filter(|app| app.windowed && app.category.as_deref() == Some(category.as_str()))
                .collect();
            if members.is_empty() {
                continue;
            }
            entries.push(Entry::Section(category_label(&category)));
            for app in members {
                shown.insert(app.id.clone());
                entries.push(application_entry(app));
            }
        }

        let uncategorized: Vec<_> = apps
            .iter()
            .filter(|app| app.windowed && app.category.is_none())
            .collect();
        if !uncategorized.is_empty() {
            if !entries
                .iter()
                .all(|entry| matches!(entry, Entry::Header(_)))
            {
                entries.push(Entry::Separator);
            }
            for app in uncategorized {
                shown.insert(app.id.clone());
                entries.push(application_entry(app));
            }
        }

        // The XDG desktop-entry catalog belongs to the host session. Keep it visually and
        // semantically separate from manifest apps above: these commands run with the user's
        // normal host permissions and are not wrapped in an Aurora domain.
        let host_apps = super::host_apps::snapshot();
        let (have_host_apps, host_apps_loading) = match host_apps {
            super::host_apps::Catalog::Ready(host_apps) => {
                let have = !host_apps.is_empty();
                if have {
                    entries.push(Entry::Separator);
                    entries.push(Entry::Header(
                        "Host applications · normal session access".into(),
                    ));
                    let mut by_category = std::collections::BTreeMap::<String, Vec<_>>::new();
                    for app in host_apps {
                        by_category
                            .entry(app.category.clone())
                            .or_default()
                            .push(app);
                    }
                    for (category, members) in by_category {
                        entries.push(Entry::Section(category));
                        for app in members {
                            let mut entry = Entry::item(
                                &display_text(&app.name, 120),
                                Action::LaunchHostApp {
                                    argv: app.argv,
                                    working_dir: app.working_dir,
                                    run_in_terminal: app.terminal,
                                },
                            );
                            if app.terminal && !terminal_available {
                                entry = entry.disabled("no terminal found");
                            } else if app.terminal {
                                entry = entry.note("host · terminal");
                            } else {
                                entry = entry.note("host");
                            }
                            entries.push(entry);
                        }
                    }
                }
                if !have {
                    entries.push(Entry::Separator);
                    entries.push(Entry::Header("Host applications".into()));
                }
                entries.push(
                    Entry::item("Refresh host applications", Action::RefreshHostApps)
                        .note("rescan"),
                );
                (have, false)
            }
            super::host_apps::Catalog::Loading => {
                entries.push(Entry::Separator);
                entries.push(Entry::Header("Host applications".into()));
                entries.push(
                    Entry::item("Scanning installed applications…", Action::CloseSettings)
                        .disabled("the list will appear when scanning finishes"),
                );
                (false, true)
            }
            super::host_apps::Catalog::Failed => {
                entries.push(Entry::Separator);
                entries.push(Entry::Header("Host applications".into()));
                entries.push(
                    Entry::item("Application list unavailable", Action::CloseSettings)
                        .disabled("catalog scan could not start"),
                );
                entries.push(
                    Entry::item("Retry host application scan", Action::RefreshHostApps)
                        .note("rescan"),
                );
                (false, false)
            }
        };

        if shown.is_empty() && !have_host_apps && !host_apps_loading {
            let note = match self.registry.status {
                Status::NoBus => "bus unavailable",
                Status::Pending => "loading app catalog",
                Status::Failed(_) => "registry unavailable",
                Status::Ok => "no windowed apps registered",
            };
            entries.push(
                Entry::item("No applications available", Action::OpenLauncher).disabled(note),
            );
        }

        entries.push(Entry::Separator);
        entries.push(Entry::item(
            "Full application catalog…",
            Action::OpenLauncher,
        ));
        self.open_entries(entries, at, out);
        if host_apps_loading {
            self.applications_menu_pending = Some((at, out));
            self.applications_menu_redraw_requested = false;
        }
    }

    /// The host pump calls this while idle; it requests only one redraw when
    /// the asynchronous catalog result arrives.
    pub(crate) fn take_host_app_menu_refresh_request(&mut self) -> bool {
        if self.applications_menu_pending.is_some()
            && !self.applications_menu_redraw_requested
            && super::host_apps::discovery_finished()
        {
            self.applications_menu_redraw_requested = true;
            return true;
        }
        false
    }

    /// Replace the loading row when host desktop-entry discovery finishes. The
    /// compositor frame loop polls this without waiting on filesystem work.
    pub(crate) fn poll_host_app_menu(&mut self) -> bool {
        let Some((at, out)) = self.applications_menu_pending else {
            return false;
        };
        if self.menu.is_none() {
            self.applications_menu_pending = None;
            self.applications_menu_redraw_requested = false;
            return false;
        }
        if !super::host_apps::discovery_finished() {
            return false;
        }
        self.open_applications_menu(at, out);
        true
    }

    /// The Deskbar's menu away from any application: Show Desktop alone.
    pub fn open_desktop_menu(&mut self, windows: usize, at: (f32, f32), out: Out) {
        self.open_entries(vec![self.desktop_entry(windows)], at, out);
    }

    /// Scroll the open popup when the pointer is over it. Coordinates and deltas are logical.
    pub fn chrome_scroll_menu(&mut self, x: f32, y: f32, delta: f32, accelerate: bool) -> bool {
        let Some(menu) = self.menu.as_mut() else {
            return false;
        };
        if x < menu.origin.0
            || x >= menu.origin.0 + menu.size.0
            || y < menu.origin.1
            || y >= menu.origin.1 + menu.size.1
        {
            return false;
        }
        let delta = menu.wheel_delta(delta, accelerate);
        if menu.scroll_by(delta) {
            self.menu_tex = None;
        }
        true
    }

    /// Track the pointer for continuous scrolling near the menu's top or bottom edge.
    pub fn chrome_edge_scroll_menu(&mut self, x: f32, y: f32) -> bool {
        let Some(menu) = self.menu.as_mut() else {
            return false;
        };
        let inside = x >= menu.origin.0
            && x < menu.origin.0 + menu.size.0
            && y >= menu.origin.1
            && y < menu.origin.1 + menu.size.1;
        menu.track_edge_scroll(inside.then_some((x - menu.origin.0, y - menu.origin.1)));
        inside
    }

    /// A dock click: the verbs of the app in item `i`, as a menu beside the dock
    /// item (above a bottom dock, and so on), with each verb's summary and its
    /// effect class. An app is only ever asked for through one of its verbs, so
    /// this is the whole of "launching" it. `out` is the output in device pixels.
    /// A dock click. A windowed app (decision 0012) opens its own window and
    /// has no verb to choose, so it is launched directly and no menu appears.
    /// Everything else gets the verb menu.
    pub fn dock_click(&mut self, i: usize, out: Out) {
        let Some(item) = self.items.get(i).filter(|it| it.clickable) else { return };
        let id = item.id.clone();
        if id == "aurora.window-switcher" {
            self.menu = None;
            return;
        }
        if let Some(a) = self.registry.apps.iter().find(|a| a.id == id).filter(|a| a.windowed && a.launchable) {
            let exec = a.exec.clone();
            self.run_windowed(&id, &exec);
            return;
        }
        self.open_verb_menu(i, out);
    }

    /// A secondary click on a dock item whose app has windows (`ids`, bottom to top): its window rows, and
    /// then whatever the item offers on its own click, so nothing is taken away by the app running.
    /// Anything not running is the plain click, as before.
    pub fn dock_secondary_click(&mut self, i: usize, out: Out, ids: Vec<String>) {
        if ids.is_empty() {
            return self.dock_click(i, out);
        }
        let Some(item) = self.items.get(i).filter(|it| it.clickable) else { return };
        let (id, label) = (item.id.clone(), item.label.clone());
        let Some(at) = self.dock_menu_at(i, out) else { return };
        let mut e = vec![Entry::Header(display_name(&label))];
        e.extend(self.window_entries(&ids));
        e.push(Entry::Separator);
        if self.registry.apps.iter().any(|a| a.id == id && a.windowed && a.launchable) {
            e.push(Entry::item("New Window", Action::NewWindow(id)));
        } else {
            e.extend(self.verb_entries(&id, &label).into_iter().skip(1));
        }
        self.open_entries(e, at, out);
    }

    fn dock_menu_at(&mut self, i: usize, out: Out) -> Option<(f32, f32)> {
        let l = self.layout(out.0, out.1);
        let r = l.items.get(i).copied()?;
        let s = self.scale as f32;
        let (px, py) = (l.panel.x as f32 / s, l.panel.y as f32 / s);
        let (pr, pb) = ((l.panel.x + l.panel.w) as f32 / s, (l.panel.y + l.panel.h) as f32 / s);
        Some(match self.dock.edge {
            DockEdge::Bottom => (r.x as f32 / s, py),
            DockEdge::Top => (r.x as f32 / s, pb),
            DockEdge::Left => (pr, r.y as f32 / s),
            DockEdge::Right => (px, r.y as f32 / s),
        })
    }

    pub fn open_verb_menu(&mut self, i: usize, out: Out) {
        let Some(item) = self.items.get(i).filter(|it| it.clickable) else { return };
        let (id, label) = (item.id.clone(), item.label.clone());
        let Some(at) = self.dock_menu_at(i, out) else { return };
        let s = self.scale as f32;
        let entries = self.verb_entries(&id, &label);
        let mut m = Menu::new(entries);
        let font = self.font.size;
        m.layout(&mut self.text, font, self.scale, at, (out.0 as f32 / s, out.1 as f32 / s));
        self.menu_seq += 1;
        tracing::info!("menu: verbs of {id} ({} entries); ease-out cubic, {} ms", m.entries.len(), super::motion::MENU_MS);
        self.menu = Some(m);
        self.menu_tex = None;
    }

    /// The rows of an app's verb menu. A header with the app's name, then one
    /// row per verb: name, summary, effect tag. When there is nothing to
    /// choose, one disabled row says why, from the registry's `Status`.
    fn verb_entries(&self, app: &str, name: &str) -> Vec<Entry> {
        let reg = &self.registry;
        let mut e = vec![Entry::Header(name.to_string())];
        // Installed but not launchable: say why instead of listing verbs that
        // cannot run. The registry decided this (apps.App.Launchable).
        if let Some(a) = reg.apps.iter().find(|a| a.id == app).filter(|a| !a.launchable) {
            e.push(Entry::item("Cannot launch", Action::CloseSettings).disabled(&a.problem));
            return e;
        }
        let names: &[String] = reg.apps.iter().find(|a| a.id == app).map_or(&[], |a| &a.verbs);
        if names.is_empty() {
            let why = match &reg.status {
                Status::NoBus => "no registry (no --bus-socket)".to_string(),
                Status::Pending => "asking the registry...".to_string(),
                Status::Failed(_) => "registry unreachable".to_string(),
                Status::Ok => "this app declares no verbs".to_string(),
            };
            e.push(Entry::item("No verbs", Action::CloseSettings).disabled(&why));
            return e;
        }
        for v in names {
            let detail = reg.verbs.as_ref().and_then(|all| all.iter().find(|d| d.app == app && d.name == *v));
            let mut row = Entry::item(&display_name(v), Action::RunVerb { app: app.into(), verb: v.clone() });
            row = match (reg.verbs.as_ref(), detail) {
                (_, Some(d)) => {
                    let (text, tone) = effect_tag(&d.effect);
                    let row = row.tag(&text, tone);
                    if d.summary.is_empty() { row } else { row.note(&display_text(&d.summary, 60)) }
                }
                // The registry answered the app list but not the verb details: say that, do not guess.
                _ => row.tag("effect unknown", Tone::Caution),
            };
            e.push(row);
        }
        if let Status::Failed(_) = &reg.status {
            e.push(Entry::Separator);
            e.push(Entry::item("Registry unreachable", Action::CloseSettings).disabled("showing the last answer"));
        }
        e
    }

    pub fn open_settings(&mut self) {
        self.menu = None;
        self.families = self.text.ui_families();
        tracing::info!("settings: open; ease-out cubic, {PANEL_MS} ms");
        self.settings = Some(SettingsState {
            page: 0,
            sel: None,
            hover: None,
            status: "Changes are saved to the theme file and apply at once.".into(),
            focused: true,
            appear: Appear::new(PANEL_MS),
            pos: None,
            grab: None,
            rect: None,
            placed: vec![],
            logged: false,
            pages: vec![],
            built: Default::default(),
            min_h: 0.0,
            tkey: String::new(),
            key: String::new(),
        });
        self.settings_tex = None;
    }

    pub fn set_status(&mut self, s: String) {
        if let Some(st) = &mut self.settings {
            st.status = s;
        }
    }

    // ---- pointer ---------------------------------------------------------------

    fn local(r: Rect, dp: (f64, f64), s: f64) -> (f32, f32) {
        (((dp.0 - r.x as f64) / s) as f32, ((dp.1 - r.y as f64) / s) as f32)
    }

    pub fn chrome_contains(&self, dp: (f64, f64), out: Out) -> bool {
        self.menu_rect().is_some_and(|r| r.contains(dp.0, dp.1))
            || self.settings_rect(out).is_some_and(|r| r.contains(dp.0, dp.1))
            // A surface band is chrome too: a press that lands on it belongs to
            // the band (which either starts an action or swallows it), never to
            // the window underneath.
            || self.surface_headers.iter().any(|h| h.contains(dp))
    }

    /// A panel move is in progress, so the pointer belongs to chrome wherever
    /// it is: dragging a panel must not also drag through to a client.
    pub fn chrome_grabbing(&self) -> bool {
        self.settings.as_ref().is_some_and(|st| st.grab.is_some())
    }

    pub fn menu_contains(&self, dp: (f64, f64)) -> bool {
        self.menu_rect().is_some_and(|r| r.contains(dp.0, dp.1))
    }

    /// The pointer moved to `dp` (device pixels): update hover highlights.
    pub fn chrome_motion(&mut self, dp: (f64, f64), out: Out) {
        let s = self.scale;
        if let (Some(r), Some(m)) = (self.menu_rect(), self.menu.as_mut()) {
            m.hover = if r.contains(dp.0, dp.1) {
                let (x, y) = Self::local(r, dp, s);
                m.hit(x, y)
            } else {
                None
            };
        }
        if let Some(r) = self.settings_rect(out) {
            // A move in progress owns the pointer: no hover, no hit-testing.
            if let Some(st) = &mut self.settings {
                if let Some((gx, gy)) = st.grab {
                    st.pos = Some(((dp.0 - gx) / s, (dp.1 - gy) / s));
                    st.hover = None;
                    return;
                }
            }
            if let Some(st) = &mut self.settings {
                st.hover = if r.contains(dp.0, dp.1) {
                    let (x, y) = Self::local(r, dp, s);
                    st.built.hots.iter().position(|h| h.r.contains(x, y))
                } else {
                    None
                };
            }
        }
    }

    /// A left-button press at `dp`.
    pub fn chrome_press(&mut self, dp: (f64, f64), out: Out) -> Press {
        let s = self.scale;
        if let Some(r) = self.menu_rect() {
            if r.contains(dp.0, dp.1) {
                let (x, y) = Self::local(r, dp, s);
                if self.menu.as_mut().unwrap().toggle_section(x, y) {
                    self.menu_tex = None;
                    return Press::Swallow;
                }
                let m = self.menu.as_ref().unwrap();
                return match m.hit(x, y).and_then(|i| m.action_at(i)) {
                    Some(a) => {
                        self.menu = None;
                        Press::Act(a)
                    }
                    None => Press::Swallow,
                };
            }
            // A click anywhere else dismisses the menu and goes no further.
            self.menu = None;
            return Press::Swallow;
        }
        if let Some(r) = self.settings_rect(out) {
            let st = self.settings.as_mut().unwrap();
            if r.contains(dp.0, dp.1) {
                st.focused = true;
                let (x, y) = Self::local(r, dp, s);
                let kind = st.built.hots.iter().find(|h| h.r.contains(x, y)).map(|h| (h.kind.clone(), h.row));
                return match kind {
                    Some((HotKind::Do(e), row)) => {
                        st.sel = row;
                        Press::Act(Action::Edit(e))
                    }
                    Some((HotKind::ChooseWallpaperVideo, row)) => {
                        st.sel = row;
                        Press::Act(Action::ChooseWallpaperVideo)
                    }
                    Some((HotKind::Tab(i), _)) => {
                        st.page = i;
                        st.sel = None;
                        Press::Swallow
                    }
                    Some((HotKind::Close, _)) => Press::Act(Action::CloseSettings),
                    None => {
                        // The title band is the handle. Grab it by the offset
                        // from the panel's top-left, so the point under the
                        // pointer stays under the pointer for the whole move.
                        if y <= st.built.drag_h {
                            st.grab = Some((dp.0 - r.x as f64, dp.1 - r.y as f64));
                            tracing::debug!("settings: move started, grabbed at {:.0},{:.0} inside the panel", dp.0 - r.x as f64, dp.1 - r.y as f64);
                        }
                        Press::Swallow
                    }
                };
            }
            st.focused = false;
        }
        // The surface header is checked LAST, so an open menu or settings panel
        // (which float above it) keeps the press; otherwise a band is chrome and
        // takes the click, starting its action when one is under the pointer.
        if self.header_press(dp) {
            return Press::Swallow;
        }
        Press::Pass
    }

    /// The button that chrome took came up. Ends a panel move, if one was
    /// running. Called for every release chrome swallowed, so it must be
    /// cheap and must not care whether a move was in progress.
    pub fn chrome_release(&mut self) {
        if let Some(st) = &mut self.settings {
            if st.grab.take().is_some() {
                tracing::info!("settings: moved to {:?} (logical top-left; None would be centred)", st.pos);
            }
        }
    }

    // ---- keyboard --------------------------------------------------------------

    pub fn captures_keys(&self) -> bool {
        self.menu.is_some() || self.settings.as_ref().is_some_and(|s| s.focused)
    }

    /// One key press (a keysym) while chrome has the keyboard.
    pub fn chrome_key(&mut self, sym: u32) -> Option<Action> {
        use smithay::input::keyboard::keysyms as k;
        if let Some(m) = &mut self.menu {
            return match m.key(sym) {
                MenuKey::Handled => None,
                MenuKey::Close => {
                    self.menu = None;
                    None
                }
                MenuKey::Act(a) => {
                    self.menu = None;
                    Some(a)
                }
            };
        }
        let st = self.settings.as_mut()?;
        let n = st.pages.len().max(1);
        let rows = st.pages.get(st.page).map_or(0, |p| p.rows.len());
        match sym {
            k::KEY_Escape => return Some(Action::CloseSettings),
            k::KEY_Tab => {
                st.page = (st.page + 1) % n;
                st.sel = None;
            }
            k::KEY_ISO_Left_Tab => {
                st.page = (st.page + n - 1) % n;
                st.sel = None;
            }
            k::KEY_Down if rows > 0 => st.sel = Some(st.sel.map_or(0, |i| (i + 1) % rows)),
            k::KEY_Up if rows > 0 => {
                st.sel = Some(st.sel.map_or(rows - 1, |i| (i + rows - 1) % rows))
            }
            k::KEY_Return | k::KEY_KP_Enter | k::KEY_space => {
                let row = st.sel.and_then(|i| st.pages.get(st.page)?.rows.get(i));
                if row.is_some_and(|r| {
                    matches!(&r.ctl, settings::Control::ChooseWallpaperVideo { .. })
                }) {
                    return Some(Action::ChooseWallpaperVideo);
                }
            }
            k::KEY_Left | k::KEY_Right => {
                let row = st.sel.and_then(|i| st.pages.get(st.page)?.rows.get(i));
                let e = row.and_then(|r| if sym == k::KEY_Left { r.left.clone() } else { r.right.clone() });
                return e.map(Action::Edit);
            }
            _ => {}
        }
        None
    }

    // ---- GPU -------------------------------------------------------------------

    pub(super) fn prepare_chrome(&mut self, r: &mut GlesRenderer, size: Size<i32, Physical>) -> Res<()> {
        self.prepare_menu(r)?;
        self.prepare_settings(r, size)
    }

    fn import(r: &mut GlesRenderer, c: &Canvas) -> Res<GlesTexture> {
        Ok(r.import_memory(&c.rgba, Fourcc::Abgr8888, Size::<i32, BufferCoords>::from((c.w as i32, c.h as i32)), false)?)
    }

    fn prepare_menu(&mut self, r: &mut GlesRenderer) -> Res<()> {
        let Some(mut m) = self.menu.take() else {
            self.menu_tex = None;
            return Ok(());
        };
        if !m.logged {
            m.logged = true;
            tracing::info!("menu: {}", m.appear.describe());
        }
        let key = format!("{}|{:?}|{}|{}|{}|{}", self.menu_seq, m.hover, self.scale, self.rev, self.glass_on, self.font.size);
        if self.menu_tex.as_ref().is_none_or(|(k, _)| *k != key) {
            let st = self.style();
            let (c, placed) = m.draw(&mut self.text, &st);
            let s = self.scale;
            let (px, py) = (d(m.origin.0, s), d(m.origin.1, s));
            tracing::info!(
                "menu: layout scale={} panel={},{},{},{} rows=[{}] hover={:?} text={}",
                s, px, py, c.w, c.h,
                m.rows.iter().map(|r| format!("{},{},{},{}", px + d(r.x, s), py + d(r.y, s), d(r.w, s), d(r.h, s))).collect::<Vec<_>>().join(";"),
                m.hover,
                placed.iter().map(|(t, x, y, w)| format!("{}@{},{},{}", t.replace(' ', "_"), px + x, py + y, w)).collect::<Vec<_>>().join("\u{1f}")
            );
            let tex = Self::import(r, &c)?;
            self.menu_tex = Some((key, tex));
        }
        self.menu = Some(m);
        Ok(())
    }

    fn prepare_settings(&mut self, r: &mut GlesRenderer, size: Size<i32, Physical>) -> Res<()> {
        let Some(mut st) = self.settings.take() else {
            self.settings_tex = None;
            return Ok(());
        };
        if !st.logged {
            st.logged = true;
            tracing::info!("settings: {}", st.appear.describe());
        }
        let (scale, font) = (self.scale, self.font.size);
        let t = &self.snap;
        let tkey = format!("{:?}|{:?}|{:?}|{:?}|{:?}|{scale}|{}|{}x{}", t.dock, t.background, t.font, t.input, t.output, self.host_scale, size.w, size.h);
        if st.tkey != tkey {
            let ifaces = crate::deskbar::sysinfo::interfaces(&Default::default());
            let ctx = Ctx { theme: &self.snap, host_scale: self.host_scale, scale, out_phys: (size.w, size.h), refresh_mhz: self.refresh_mhz, outputs: self.outputs, families: &self.families, nested: self.nested, ifaces: &ifaces };
            st.pages = settings::pages(&ctx);
            st.min_h = (0..st.pages.len()).map(|p| settings::build(&st.pages, p, "", font, scale, 0.0, &mut self.text).size.1).fold(0.0, f32::max);
            st.tkey = tkey.clone();
        }
        let key = format!("{tkey}|{}|{:?}|{:?}|{}", st.page, st.sel, st.hover, st.status);
        // A move changes where the panel is but not what it contains, so it
        // must re-log (tests read the hotspot coordinates off that line) without
        // re-rasterising and re-importing the texture on every pointer motion.
        let moved = {
            let (w, h) = ((st.built.size.0.max(settings::WIDTH) as f64 * scale).ceil() as i32, (st.built.size.1 as f64 * scale).ceil() as i32);
            let now = place_settings(st.pos, (w, h), st.built.drag_h, (size.w, size.h), scale);
            st.rect.is_some() && st.rect != Some(now)
        };
        if st.key != key || self.settings_tex.is_none() {
            st.built = settings::build(&st.pages, st.page, &st.status, font, scale, st.min_h, &mut self.text);
            let style = self.style();
            let accent = oklab_to_u8(self.bg.accent);
            let (c, placed) = settings::draw(&st.built, st.hover, st.sel, &style, accent, &mut self.text);
            let rect = place_settings(st.pos, (c.w as i32, c.h as i32), st.built.drag_h, (size.w, size.h), scale);
            let sd = |v: f32| d(v, scale);
            tracing::info!(
                "settings: layout scale={scale} panel={},{},{},{} page={} hots=[{}] text={}",
                rect.x, rect.y, rect.w, rect.h, st.page,
                st.built.hots.iter().map(|h| format!("{},{},{},{}", rect.x + sd(h.r.x), rect.y + sd(h.r.y), sd(h.r.w), sd(h.r.h))).collect::<Vec<_>>().join(";"),
                placed.iter().map(|(t, x, y, w)| format!("{}@{},{},{}", t.replace(' ', "_"), rect.x + x, rect.y + y, w)).collect::<Vec<_>>().join("\u{1f}")
            );
            self.settings_tex = Some((key.clone(), Self::import(r, &c)?));
            st.key = key;
            st.rect = Some(rect);
            st.placed = placed.iter().map(|(t, x, y, w)| (t.clone(), *x, *y, *w)).collect();
        } else if moved {
            let (w, h) = ((st.built.size.0.max(settings::WIDTH) as f64 * scale).ceil() as i32, (st.built.size.1 as f64 * scale).ceil() as i32);
            let rect = place_settings(st.pos, (w, h), st.built.drag_h, (size.w, size.h), scale);
            st.rect = Some(rect);
            let sd = |v: f32| d(v, scale);
            tracing::info!(
                "settings: layout scale={scale} panel={},{},{},{} page={} hots=[{}] text={}",
                rect.x, rect.y, rect.w, rect.h, st.page,
                st.built.hots.iter().map(|h| format!("{},{},{},{}", rect.x + sd(h.r.x), rect.y + sd(h.r.y), sd(h.r.w), sd(h.r.h))).collect::<Vec<_>>().join(";"),
                st.placed.iter().map(|(t, x, y, w)| format!("{}@{},{},{}", t.replace(' ', "_"), rect.x + x, rect.y + y, w)).collect::<Vec<_>>().join("\u{1f}")
            );
        }
        self.settings = Some(st);
        Ok(())
    }

    /// The panels to draw over the dock, bottom to top: settings, then the menu.
    pub fn chrome_draws(&self, size: Size<i32, Physical>) -> Vec<ChromeDraw<'_>> {
        let mut v = vec![];
        let grow = |r: Rect, anchor: (f64, f64), (k, alpha): (f32, f32), tex| {
            let k = k as f64;
            let dst = Rect {
                x: (anchor.0 + (r.x as f64 - anchor.0) * k).round() as i32,
                y: (anchor.1 + (r.y as f64 - anchor.1) * k).round() as i32,
                w: (r.w as f64 * k).round() as i32,
                h: (r.h as f64 * k).round() as i32,
            };
            ChromeDraw { tex, dst, alpha }
        };
        // The Deskbar is under the menu and the settings panel (a popup is above the box it opened from), over windows.
        if let (Some((_, tex)), Some(r)) = (&self.deskbar.tex, self.deskbar.rect) {
            v.push(ChromeDraw { tex, dst: r, alpha: 1.0 });
        }
        if let (Some((_, tex)), Some(r), Some(st)) = (&self.settings_tex, self.settings_rect((size.w, size.h)), &self.settings) {
            let centre = (r.x as f64 + r.w as f64 / 2.0, r.y as f64 + r.h as f64 / 2.0);
            v.push(grow(r, centre, st.appear.frame(), tex));
        }
        if let (Some((_, tex)), Some(r), Some(m)) = (&self.menu_tex, self.menu_rect(), &self.menu) {
            let anchor = (m.anchor.0 as f64 * self.scale, m.anchor.1 as f64 * self.scale);
            v.push(grow(r, anchor, m.appear.frame(), tex));
        }
        v
    }
}

fn wallpaper_video_entries(home: &Path, dir: &Path) -> Vec<Entry> {
    const MAX_ENTRIES: usize = 2048;
    const VIDEO_EXTENSIONS: &[&str] = &[
        "avi", "m4v", "mkv", "mov", "mp4", "mpeg", "mpg", "ogv", "ts", "webm", "wmv",
    ];

    let mut entries = vec![Entry::Header("Choose video wallpaper".into())];
    let location = dir
        .strip_prefix(home)
        .ok()
        .map(|p| p.to_string_lossy().replace('\\', "/"))
        .filter(|p| !p.is_empty())
        .map(|p| format!("Home / {p}"))
        .unwrap_or_else(|| "Home".into());
    entries.push(Entry::Section(location));
    if dir != home {
        if let Some(parent) = dir.parent().filter(|p| p.starts_with(home)) {
            entries.push(
                Entry::item(
                    "← Parent folder",
                    Action::BrowseWallpaperVideo(parent.into()),
                )
                .note("Go up one folder"),
            );
        }
    }

    let read = match fs::read_dir(dir) {
        Ok(read) => read,
        Err(err) => {
            entries.push(
                Entry::item("Cannot read this folder", Action::ChooseWallpaperVideo)
                    .disabled(&err.to_string()),
            );
            return entries;
        }
    };
    let mut folders = Vec::<(String, PathBuf)>::new();
    let mut videos = Vec::<(String, PathBuf)>::new();
    let mut truncated = false;
    for (index, result) in read.enumerate() {
        if index >= MAX_ENTRIES {
            truncated = true;
            break;
        }
        let Ok(entry) = result else { continue };
        let Some(name) = entry.file_name().to_str().map(str::to_owned) else {
            continue;
        };
        if name.is_empty() || name.starts_with('.') {
            continue;
        }
        let Ok(kind) = entry.file_type() else {
            continue;
        };
        // Skip symlinks, including symlinked directories and files. The chooser intentionally
        // stays within the user's home tree and never follows an alias outside it.
        if kind.is_symlink() {
            continue;
        }
        let path = entry.path();
        if kind.is_dir() {
            // `dir` was canonicalized and `file_type` did not follow symlinks, so this direct
            // child stays under HOME without another filesystem round-trip for every row.
            if path.to_str().is_some() {
                folders.push((name, path));
            }
        } else if kind.is_file()
            && path
                .extension()
                .and_then(|e| e.to_str())
                .is_some_and(|e| VIDEO_EXTENSIONS.contains(&e.to_ascii_lowercase().as_str()))
        {
            if path.to_str().is_some() {
                videos.push((name, path));
            }
        }
    }
    let sort = |items: &mut Vec<(String, PathBuf)>| {
        items.sort_by(|a, b| {
            a.0.to_lowercase()
                .cmp(&b.0.to_lowercase())
                .then(a.0.cmp(&b.0))
        });
    };
    sort(&mut folders);
    sort(&mut videos);

    let have_folders = !folders.is_empty();
    for (name, path) in folders {
        entries.push(
            Entry::item(&format!("{name}  ›"), Action::BrowseWallpaperVideo(path)).note("Folder"),
        );
    }
    if !videos.is_empty() {
        entries.push(Entry::Separator);
        for (name, path) in videos {
            entries.push(Entry::item(&name, Action::UseWallpaperVideo(path)).note("Video"));
        }
    } else {
        if have_folders {
            entries.push(Entry::Separator);
        }
        entries.push(
            Entry::item(
                "No supported video files in this folder",
                Action::ChooseWallpaperVideo,
            )
            .disabled("Try another folder. Supported formats depend on ffmpeg."),
        );
    }
    if truncated {
        entries.push(Entry::Separator);
        entries.push(
            Entry::item("Folder list shortened", Action::ChooseWallpaperVideo)
                .disabled("Showing the first 2,048 directory entries."),
        );
    }
    entries
}

fn application_entry(app: &super::apps::AppEntry) -> Entry {
    if !app.launchable {
        return Entry::item(&app.name, Action::NewWindow(app.id.clone())).disabled(
            if app.problem.is_empty() {
                "cannot launch"
            } else {
                &app.problem
            },
        );
    }
    Entry::item(&app.name, Action::NewWindow(app.id.clone())).note("Open app")
}

fn category_label(category: &str) -> String {
    category
        .split(['-', '_'])
        .filter(|part| !part.is_empty())
        .map(|part| {
            let mut chars = part.chars();
            chars
                .next()
                .map(|first| first.to_uppercase().collect::<String>() + chars.as_str())
                .unwrap_or_default()
        })
        .collect::<Vec<_>>()
        .join(" ")
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::shell::apps::{AppEntry, VerbEntry};

    fn shell(status: Status, verbs: Vec<String>, details: Option<Vec<VerbEntry>>) -> Shell {
        let mut s = Shell::new();
        s.registry.apps = vec![AppEntry { id: "a.b".into(), name: "Ab".into(), verbs, launchable: true, problem: String::new(), windowed: false, exec: String::new(), category: None }];
        s.registry.verbs = details;
        s.registry.status = status;
        s
    }

    fn rows(e: &[Entry]) -> Vec<(String, bool, Option<String>, Option<(String, Tone)>)> {
        e.iter().filter_map(|e| match e {
            Entry::Item { label, enabled, note, tag, .. } => Some((label.clone(), *enabled, note.clone(), tag.clone())),
            _ => None,
        }).collect()
    }

    #[test]
    fn deskbar_host_menu_offers_the_matching_app_wide_policy_action() {
        let mut s = Shell::new();
        s.open_network_host_menu(
            "win-atlas",
            "tracker.example",
            false,
            (10.0, 10.0),
            (800, 600),
        );
        let Entry::Item {
            label,
            action,
            note,
            ..
        } = &s.menu.as_ref().unwrap().entries[1]
        else {
            panic!("missing block action")
        };
        assert_eq!(label, "Block for this app");
        assert_eq!(note.as_deref(), Some("all windows"));
        assert_eq!(
            action,
            &Action::SetNetworkHost {
                domain: "win-atlas".into(),
                host: "tracker.example".into(),
                blocked: true
            }
        );

        s.open_network_host_menu(
            "win-atlas",
            "tracker.example",
            true,
            (10.0, 10.0),
            (800, 600),
        );
        let Entry::Item { label, action, .. } = &s.menu.as_ref().unwrap().entries[1] else {
            panic!("missing unblock action")
        };
        assert_eq!(label, "Unblock for this app");
        assert_eq!(
            action,
            &Action::SetNetworkHost {
                domain: "win-atlas".into(),
                host: "tracker.example".into(),
                blocked: false
            }
        );
    }

    #[test]
    fn an_app_without_verbs_gets_one_disabled_row_with_the_reason_from_the_registry_status() {
        for (st, why) in [(Status::Ok, "this app declares no verbs"), (Status::Pending, "asking the registry..."), (Status::NoBus, "no registry (no --bus-socket)"), (Status::Failed("x".into()), "registry unreachable")] {
            let r = rows(&shell(st, vec![], None).verb_entries("a.b", "Ab"));
            assert_eq!(r, vec![("No verbs".into(), false, Some(why.into()), None)]);
        }
    }

    #[test]
    fn each_effect_class_is_tagged_and_unknown_or_missing_ones_are_never_plain() {
        use crate::trusted::socket::effect as e;
        assert_eq!(effect_tag(e::READ), ("read".into(), Tone::Plain));
        assert_eq!(effect_tag(e::WRITE), ("write".into(), Tone::Caution));
        assert_eq!(
            effect_tag(e::DESTRUCTIVE),
            ("!! destructive".into(), Tone::Danger)
        );
        assert_eq!(
            effect_tag(e::EXTERNAL),
            ("!! external".into(), Tone::Danger)
        );
        assert!(!e::gated(e::READ) && !e::gated(e::WRITE));
        assert!(e::gated(e::DESTRUCTIVE) && e::gated(e::EXTERNAL) && e::gated(""));
        assert_eq!(effect_tag("").1, Tone::Caution);
        assert_eq!(effect_tag("nuke\u{1b}").1, Tone::Danger);
        let d = |n: &str, e: &str| VerbEntry { app: "a.b".into(), name: n.into(), effect: e.into(), summary: "S".into() };
        let r = rows(&shell(Status::Ok, vec!["x@v1".into(), "y@v1".into()], Some(vec![d("x@v1", "read")])).verb_entries("a.b", "Ab"));
        assert_eq!(r[0].3, Some(("read".into(), Tone::Plain)));
        assert_eq!(r[0].2.as_deref(), Some("S"));
        assert_eq!(r[1].3, Some(("effect unknown".into(), Tone::Caution)), "a verb the registry did not describe is not safe");
        let r = rows(&shell(Status::Ok, vec!["x@v1".into()], None).verb_entries("a.b", "Ab"));
        assert_eq!(r[0].3.as_ref().map(|t| t.0.as_str()), Some("effect unknown"));
    }
}

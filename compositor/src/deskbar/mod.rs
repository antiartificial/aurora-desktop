//! The Deskbar: a glass box listing every application that has a window, each opening to its windows
//! (BeOS's expando), with what can honestly be said about its CPU, memory and network. Decision 0021
//! says why it is the compositor's and not a client's, and what it does not show.
//!
//! The compositor draws it because it must list the windows of sandboxed apps, and the only thing that
//! sees every window is the `Space` the compositor already owns. A client that could list them would
//! have to be handed a "see every window" capability, and an always-running app holding that is
//! strictly more dangerous than this box.
//!
//! It is chrome in the scene, like the dock: drawn with chrome glass behind it, present in captures
//! (what a person sees is what a capture sees), and swallowing the pointer over it. It takes no keyboard
//! focus and restyles nothing a client can see.
//!
//! The pieces: `model` (what is true, as data, and the words for it), `sample` (the cgroup and /proc
//! reads that numbers may come from), `feed` (the bus thread that learns network activity), `draw`
//! (layout and pixels). This file is the state and the glue to the `Space` and the pointer.

pub mod sysinfo;
pub mod draw;
pub mod feed;
pub mod model;
pub mod sample;

use std::{
    collections::{HashMap, HashSet},
    process::{Command, Stdio},
    sync::mpsc::{self, Receiver, Sender, TryRecvError},
    time::{Duration, Instant},
};

use smithay::{
    desktop::Window,
    utils::IsAlive,
    reexports::wayland_server::Resource,
    wayland::{seat::WaylandFocus, shell::xdg::XdgToplevelSurfaceData},
};

use crate::{
    Aurora,
    shell::{layout::Rect, motion::Ease},
    windeco::win_key,
};
use draw::{Kind, Placed, View};
use model::{ActiveInvoke, Dom, Figures, Group, Net, SysFigures, Win};

/// How often the cgroup and /proc figures are read. A rate over less than this is mostly noise.
const SAMPLE_EVERY: Duration = Duration::from_secs(1);

#[derive(Default)]
pub struct Deskbar {
    /// What the bus thread last said about the network.
    pub net: Net,
    /// Active running verb invocations announced on `invoke.started`.
    pub invokes: Vec<ActiveInvoke>,
    /// A `--bus-socket` was given: silence from the bus then means "nothing", not "no bus".
    pub watching: bool,
    pub(crate) sampler: sample::Sampler,
    figures: HashMap<String, Figures>,
    sys: SysFigures,
    last_sample: Option<Instant>,
    /// Shown now. Sampling stops when it is not: nothing is read for a box nobody can see.
    shown: bool,
    /// The pid that connected for each domain on screen, so its cgroup can be found at the next reading.
    pids: HashMap<String, i32>,
    gseq: HashMap<String, u64>,
    wseq: HashMap<String, u64>,
    next_seq: u64,
    expanded: HashSet<String>,
    ease: HashMap<String, Ease>,
    /// The row under the pointer.
    pub hover: Option<Kind>,
    /// Per application row (by group key): the name shown and the ids of its windows, hidden ones included.
    /// What a menu on that row acts on, so it never acts on a different set than the row lists.
    members: HashMap<String, (String, Vec<String>)>,
    /// The rows of the last raster, relative to the box.
    placed: Vec<Placed>,
    key: String,
    net_action_tx: Option<Sender<NetActionResult>>,
    net_action_rx: Option<Receiver<NetActionResult>>,
    cancel_action_tx: Option<Sender<CancelActionResult>>,
    cancel_action_rx: Option<Receiver<CancelActionResult>>,
}

struct NetActionResult {
    domain: String,
    host: String,
    blocked: bool,
    ok: bool,
}

struct CancelActionResult {
    request_id: String,
    ok: bool,
    note: String,
}

/// A window as the Deskbar sees it, before grouping.
struct Seen {
    id: String,
    app_id: String,
    title: String,
    focused: bool,
    hidden: bool,
    dom: Dom,
}

impl Aurora {
    pub fn set_network_host_block(&mut self, domain: String, host: String, blocked: bool) {
        if self.deskbar.net_action_tx.is_none() {
            let (tx, rx) = mpsc::channel();
            self.deskbar.net_action_tx = Some(tx);
            self.deskbar.net_action_rx = Some(rx);
        }
        let tx = self.deskbar.net_action_tx.as_ref().unwrap().clone();
        let failed_tx = tx.clone();
        let failed_notice = (domain.clone(), host.clone(), blocked);
        let (d, h, action) = (
            domain.clone(),
            host.clone(),
            if blocked { "block" } else { "unblock" },
        );
        let bin = std::env::var_os("AURORA_DOMAIN_BIN").unwrap_or_else(|| "domain".into());
        let worker = std::thread::Builder::new()
            .name("deskbar-net-policy".into())
            .spawn(move || {
                let result = Command::new(bin)
                    .args(["net-profile", &d, action, &h])
                    .stdin(Stdio::null())
                    .output();
                let ok = match result {
                    Ok(out) if out.status.success() => {
                        tracing::info!(
                            "deskbar network policy: {}",
                            String::from_utf8_lossy(&out.stdout).trim()
                        );
                        true
                    }
                    Ok(out) => {
                        tracing::warn!(
                            "deskbar network policy failed: {}",
                            String::from_utf8_lossy(&out.stderr).trim()
                        );
                        false
                    }
                    Err(e) => {
                        tracing::error!("deskbar network policy helper unavailable: {e}");
                        false
                    }
                };
                let _ = tx.send(NetActionResult {
                    domain,
                    host,
                    blocked,
                    ok,
                });
            });
        if let Err(e) = worker {
            tracing::error!("deskbar network policy helper could not start: {e}");
            let (domain, host, blocked) = failed_notice;
            let _ = failed_tx.send(NetActionResult {
                domain,
                host,
                blocked,
                ok: false,
            });
        }
    }

    fn take_network_action_notices(&mut self) -> Vec<String> {
        let mut notes = Vec::new();
        let Some(rx) = self.deskbar.net_action_rx.as_ref() else {
            return notes;
        };
        loop {
            let result = match rx.try_recv() {
                Ok(r) => r,
                Err(TryRecvError::Empty | TryRecvError::Disconnected) => break,
            };
            if result.ok {
                if let Some(domain) = self.deskbar.net.domains.get_mut(&result.domain) {
                    for host in &mut domain.hosts {
                        if host.host == result.host {
                            host.profile_blocked = result.blocked;
                        }
                    }
                }
                notes.push(format!(
                    "{} {} for this app",
                    if result.blocked {
                        "Blocked"
                    } else {
                        "Unblocked"
                    },
                    result.host
                ));
            } else {
                notes.push("Network profile change failed; see compositor log for details".into());
            }
        }
        notes
    }

    /// Ask the controller (`registry.cancel@v1`) to cancel a running verb off the main loop.
    pub fn cancel_invoke(&mut self, request_id: String) {
        let Some(sock) = self.shell.registry.sock.clone() else {
            self.shell.set_status("Cannot cancel invoke: no bus socket configured".into());
            return;
        };
        if self.deskbar.cancel_action_tx.is_none() {
            let (tx, rx) = mpsc::channel();
            self.deskbar.cancel_action_tx = Some(tx);
            self.deskbar.cancel_action_rx = Some(rx);
        }
        let tx = self.deskbar.cancel_action_tx.as_ref().unwrap().clone();
        let req_id = request_id.clone();
        let worker = std::thread::Builder::new()
            .name("deskbar-cancel-invoke".into())
            .spawn(move || {
                let payload = serde_json::json!({"request_id": req_id});
                let res = match crate::trusted::verify::call_to(&sock, "registry", "registry.cancel@v1", Some(payload)) {
                    Ok(reply) => {
                        let ok = reply["ok"].as_bool().unwrap_or(false);
                        let note = reply["note"]
                            .as_str()
                            .or_else(|| reply["error"].as_str())
                            .unwrap_or(if ok { "Verb cancelled" } else { "Cancel failed" })
                            .to_string();
                        tracing::info!("deskbar: registry.cancel@v1 {req_id} -> ok={ok} note={note:?}");
                        CancelActionResult { request_id: req_id, ok, note }
                    }
                    Err(e) => {
                        tracing::warn!("deskbar: registry.cancel@v1 {req_id} failed: {e}");
                        CancelActionResult {
                            request_id: req_id,
                            ok: false,
                            note: format!("Cancel failed: {e}"),
                        }
                    }
                };
                let _ = tx.send(res);
            });
        if let Err(e) = worker {
            tracing::error!("deskbar cancel worker could not start: {e}");
            self.shell.set_status("Cancel failed: could not start worker".into());
        }
    }

    fn take_cancel_action_notices(&mut self) -> Vec<String> {
        let mut notes = Vec::new();
        let Some(rx) = self.deskbar.cancel_action_rx.as_ref() else {
            return notes;
        };
        loop {
            let result = match rx.try_recv() {
                Ok(r) => r,
                Err(TryRecvError::Empty | TryRecvError::Disconnected) => break,
            };
            if result.ok {
                self.deskbar.invokes.retain(|inv| inv.request_id != result.request_id);
            }
            notes.push(result.note);
        }
        notes
    }

    fn deskbar_seen(&mut self) -> (Vec<Seen>, bool) {
        self.shell.hidden.retain(|(w, _)| w.alive());
        let hidden: Vec<Window> = self.shell.hidden.iter().map(|(w, _)| w.clone()).collect();
        let wins: Vec<Window> = self.space.elements().cloned().chain(hidden.iter().cloned()).collect();
        let (mut out, mut fullscreen) = (vec![], false);
        let mut pids: HashMap<String, i32> = HashMap::new();
        for w in &wins {
            let Some(id) = win_key(w) else { continue };
            if let Some(x) = w.x11_surface() {
                // A menu or tooltip is not an application's window.
                if x.is_override_redirect() {
                    continue;
                }
                fullscreen |= x.is_fullscreen();
                // The client behind an X11 window's surface is Xwayland, whose cgroup says nothing about the
                // application: its domain is unknown, and is said to be.
                out.push(Seen { id, app_id: x.class(), title: x.title(), focused: self.is_focused(w), hidden: hidden.contains(w), dom: Dom::Unknown("X11 window") });
                continue;
            }
            let Some(t) = w.toplevel() else { continue };
            fullscreen |= t.with_pending_state(|s| s.states.contains(smithay::reexports::wayland_protocols::xdg::shell::server::xdg_toplevel::State::Fullscreen));
            let (app_id, title) = smithay::wayland::compositor::with_states(t.wl_surface(), |s| {
                let d = s.data_map.get::<XdgToplevelSurfaceData>().and_then(|d| d.lock().ok());
                d.map(|d| (d.app_id.clone().unwrap_or_default(), d.title.clone().unwrap_or_default())).unwrap_or_default()
            });
            let dom = match self.deskbar_peer(w) {
                Some(p) => {
                    pids.insert(p.name.clone(), p.pid);
                    Dom::In { name: p.name }
                }
                None => Dom::None,
            };
            out.push(Seen { id, app_id, title, focused: self.is_focused(w), hidden: hidden.contains(w), dom });
        }
        self.deskbar.pids = pids;
        (out, fullscreen)
    }

    /// Which domain a Wayland window's client is in: the kernel's own record, read once at connect by
    /// `crate::peer` (the same fact the title bar's badge shows, so the two can never disagree), never
    /// anything the client says. `None` for a client the kernel placed outside every domain.
    ///
    /// `peer` reads `None` both for "placed outside every domain" and for "its cgroup could not be read"
    /// (a process that exited between accept and the read); the second is rare enough, and fails in the
    /// direction of "not in a domain", which is the row without figures. Decision 0021 records it.
    fn deskbar_peer(&self, w: &Window) -> Option<crate::peer::PeerDomain> {
        let client = w.wl_surface()?.client()?;
        client.get_data::<crate::state::ClientState>()?.domain.clone()
    }

    /// Per frame, before the scene is composed: decide whether the box is shown and, if what it would
    /// say changed, rasterise it. The upload and the placement are `Shell::prepare_deskbar`'s.
    pub fn deskbar_frame(&mut self) {
        for note in self.take_network_action_notices() {
            self.shell.set_status(note);
        }
        for note in self.take_cancel_action_notices() {
            self.shell.set_status(note);
        }
        let cfg = self.fx.theme.deskbar.clone();
        let on = cfg.enabled && !self.shell.legacy_scene;
        let (seen, fullscreen) = if on { self.deskbar_seen() } else { (vec![], false) };
        // Hidden only when switched off, or behind something fullscreen that the box would float over.
        //
        // It is NOT hidden for having no windows, which it used to be, on the reasoning that an empty
        // box is clutter. That was wrong twice over. The Deskbar is the thing you look at to see what
        // is running, so "nothing is running" is an answer it should give rather than a reason to
        // vanish -- and it still carries the machine's own CPU and memory, which do not depend on a
        // window existing. Worse, the desktop menu's Show entry could not override it: toggling with
        // no windows open changed nothing visible, which is indistinguishable from the feature being
        // broken. That is how it was first reported.
        if !on || fullscreen {
            self.deskbar.shown = false;
            self.deskbar.placed.clear();
            self.deskbar.key.clear();
            self.deskbar.hover = None;
            self.shell.deskbar.show = false;
            return;
        }
        let groups = self.deskbar_groups(seen);
        let live: HashSet<&str> = groups.iter().map(|g| g.key.as_str()).collect();
        self.deskbar.expanded.retain(|k| live.contains(k.as_str()));
        self.deskbar.ease.retain(|k, _| live.contains(k.as_str()));
        let ms = cfg.ease_ms;
        let expand: Vec<f32> = groups
            .iter()
            .map(|g| {
                let target = self.deskbar.expanded.contains(&g.key) as u8 as f32;
                let e = self.deskbar.ease.entry(g.key.clone()).or_insert_with(|| Ease::at(target));
                e.set(target, ms);
                e.value(ms)
            })
            .collect();
        let st = &self.shell;
        let scale = st.scale;
        let p = self.output_physical();
        let usable = st.usable(p.w, p.h);
        // Below the clock and the margin: what is left of the output's height, logical.
        let max_h = ((usable.h as f64 / scale) as f32 - cfg.margin - 130.0).max(120.0);
        let style = draw::Style { cfg: &cfg, scale, font: st.font_size(), glass_on: st.glass_enabled(), radius: st.glass_radius(), max_h };
        let view = View {
            groups: &groups,
            expand: &expand,
            figures: &self.deskbar.figures,
            net: &self.deskbar.net,
            invokes: &self.deskbar.invokes,
            net_watching: self.deskbar.watching,
            sys: self.deskbar.sys.clone(),
            hover: self.deskbar.hover.clone(),
        };
        let key = draw::key(&view, &style);
        let rebuilt = (key != self.deskbar.key).then(|| draw::build(&view, &style, &mut self.shell.text));
        self.deskbar.shown = true;
        self.shell.deskbar.show = true;
        self.shell.deskbar.edge = cfg.edge;
        self.shell.deskbar.margin = cfg.margin;
        if let Some(r) = rebuilt {
            self.deskbar.key = r.key.clone();
            self.deskbar.placed = r.rows.clone();
            self.shell.deskbar.pending = Some(r);
        }
    }

    /// The registry name of the app a launch domain was made for, from the domain's own name.
    ///
    /// `win-<prefix>-<hash>-<random>`, where hash is the first four bytes of sha256 over the
    /// full app id (`invoke.LaunchDomainName`). Matching on the hash and not the prefix is the
    /// point: the prefix is truncated to eight characters and so is ambiguous.
    fn deskbar_app_from_domain(&self, dom: &model::Dom) -> Option<String> {
        let want = launch_hash(dom.name()?)?;
        self.shell.registry.apps.iter().find(|a| app_hash(&a.id) == want).map(|a| model::safe(&a.name))
    }

    /// Group the windows by (app id, domain) and give both groups and windows a stable order.
    fn deskbar_groups(&mut self, seen: Vec<Seen>) -> Vec<Group> {
        let mut groups: Vec<Group> = vec![];
        for s in seen {
            let key = format!("{}\u{1f}{}", s.app_id, draw::domain_label(&s.dom));
            // Prefer the app the DOMAIN NAME names over the app_id the client claims.
            //
            // Every Haiku app sets the same app_id ("org.aurora.interface-kit"), because it is
            // the kit's, so the registry lookup missed and every window of every kit app read
            // "org.aurora.interface-kit". The domain name is better on both counts: it is
            // exact, and it is not the client's to say.
            //
            // The controller builds it as "win-<8 chars of app>-<sha256(app id)[0..4]>-<rand>"
            // (invoke.LaunchDomainName), and the name reaches us inside the attested identity,
            // which decision 0022 already relies on. So matching the hash resolves the app
            // from data the client cannot forge. The truncated prefix is NOT used: it is eight
            // characters, so "kitchensink" and anything else beginning "kitchens" collide.
            //
            // This deliberately avoids the other available source, the `app` field the
            // controller publishes on provenance.grant.held. That would work -- the minter is
            // a session identity, so it is the controller's own word -- but decision 0016 holds
            // that nothing from a payload is ever displayed, and an exact answer from attested
            // data costs nothing and leaves that invariant alone.
            let label = match self.deskbar_app_from_domain(&s.dom).or_else(|| {
                self.shell.registry.apps.iter().find(|a| !s.app_id.is_empty() && a.id == s.app_id).map(|a| model::safe(&a.name))
            }) {
                Some(n) => n,
                None if s.app_id.is_empty() => "Unidentified".to_string(),
                None => model::safe(&s.app_id),
            };
            let win = Win { id: s.id.clone(), title: s.title, focused: s.focused, hidden: s.hidden };
            if !self.deskbar.wseq.contains_key(&s.id) {
                self.deskbar.next_seq += 1;
                self.deskbar.wseq.insert(s.id, self.deskbar.next_seq);
            }
            match groups.iter_mut().find(|g| g.key == key) {
                Some(g) => g.wins.push(win),
                None => groups.push(Group { key, label, dom: s.dom, wins: vec![win] }),
            }
        }
        for g in &groups {
            if !self.deskbar.gseq.contains_key(&g.key) {
                self.deskbar.next_seq += 1;
                self.deskbar.gseq.insert(g.key.clone(), self.deskbar.next_seq);
            }
        }
        let ids: HashSet<&str> = groups.iter().flat_map(|g| g.wins.iter().map(|w| w.id.as_str())).collect();
        self.deskbar.wseq.retain(|k, _| ids.contains(k.as_str()));
        let keys: HashSet<&str> = groups.iter().map(|g| g.key.as_str()).collect();
        self.deskbar.gseq.retain(|k, _| keys.contains(k.as_str()));
        model::order(&mut groups, &self.deskbar.gseq, &self.deskbar.wseq);
        self.deskbar.members = groups.iter().map(|g| (g.key.clone(), (g.label.clone(), g.wins.iter().map(|w| w.id.clone()).collect()))).collect();
        groups
    }

    /// After a frame: read the cgroup and /proc figures once a second, while the box is shown.
    pub fn deskbar_tick(&mut self) -> bool {
        if !self.deskbar.shown {
            self.deskbar.last_sample = None;
            return false;
        }
        if self
            .deskbar
            .last_sample
            .is_some_and(|t| t.elapsed() < SAMPLE_EVERY)
        {
            return false;
        }
        let now = Instant::now();
        self.deskbar.last_sample = Some(now);
        // Each domain's directory comes from where its client's pid is NOW: a pid that has left the domain
        // (or been reused) names nothing, and the domain simply has no figures this second.
        let mut doms: Vec<(String, String)> = vec![];
        for (name, pid) in self.deskbar.pids.iter().take(32) {
            let file = self.deskbar.sampler.roots.proc.join(pid.to_string()).join("cgroup");
            if let Some(cg) = std::fs::read_to_string(file).ok().and_then(|t| sample::domain_cgroup(&t, name)) {
                doms.push((name.clone(), cg));
            }
        }
        self.deskbar.figures = self.deskbar.sampler.domains(&doms, now);
        self.deskbar.sys = self.deskbar.sampler.system();
        // Volume does not come from the machine's files; it comes from whatever the registry's
        // poll last heard back from system.audio@v1.
        self.deskbar.sys.audio = self.shell.registry.audio;
        true
    }

    fn deskbar_row_at(&self, dp: (f64, f64)) -> Option<(Rect, Option<Kind>)> {
        let r = self.shell.deskbar_rect().filter(|r| r.contains(dp.0, dp.1))?;
        let (x, y) = (dp.0 - r.x as f64, dp.1 - r.y as f64);
        let hit = self.deskbar.placed.iter().find(|p| p.rect.contains(x, y)).map(|p| p.kind.clone());
        Some((r, hit))
    }

    /// The pointer moved to `dp` (device pixels). True when it is on the box, which then owns it.
    pub fn deskbar_hover(&mut self, dp: (f64, f64)) -> bool {
        let on = self.deskbar_row_at(dp);
        self.deskbar.hover = on.as_ref().and_then(|(_, k)| k.clone()).filter(Kind::clickable);
        on.is_some()
    }

    /// A button press at `dp`. True when the box took it, whichever button: no client sees the press or its release.
    /// A left press on an application opens or closes it; on a window, raises and focuses that window. A secondary
    /// press opens a menu on what it landed on: an application's windows, one window, or (anywhere else on the
    /// box) Show Desktop.
    pub fn deskbar_press(&mut self, dp: (f64, f64), left: bool) -> bool {
        let Some((_, hit)) = self.deskbar_row_at(dp) else { return false };
        if !left {
            self.deskbar_menu(dp, hit);
            return true;
        }
        match hit {
            Some(Kind::Header) => {
                let s = self.shell.scale;
                let at = ((dp.0 / s) as f32, (dp.1 / s) as f32);
                let p = self.output_physical();
                self.shell.open_applications_menu(at, (p.w, p.h));
            }
            Some(Kind::CancelInvoke { request_id }) => {
                tracing::info!("deskbar: cancel invoke {request_id}");
                self.cancel_invoke(request_id);
            }
            Some(Kind::DomainData { domain, host_path }) => {
                tracing::info!("deskbar: inspect domain data {domain} -> {host_path}");
                self.shell.set_status(format!("Domain {domain} data: {host_path}"));
            }
            Some(Kind::App(key)) => {
                let open = !self.deskbar.expanded.remove(&key);
                if open {
                    self.deskbar.expanded.insert(key.clone());
                }
                tracing::info!("deskbar: {} {}", if open { "expand" } else { "collapse" }, key.replace('\u{1f}', " @ "));
            }
            Some(Kind::Win(id)) => {
                tracing::info!("deskbar: raise window {id}");
                self.raise_windows(&[id]);
            }
            _ => {}
        }
        true
    }

    fn deskbar_menu(&mut self, dp: (f64, f64), hit: Option<Kind>) {
        let s = self.shell.scale;
        let at = ((dp.0 / s) as f32, (dp.1 / s) as f32);
        let p = self.output_physical();
        let out = (p.w, p.h);
        match hit {
            Some(Kind::Win(id)) => {
                let title = self.deskbar.placed.iter().find(|r| r.kind == Kind::Win(id.clone())).map(|r| r.text.clone()).unwrap_or_default();
                self.shell.open_window_menu(&title, vec![id], at, out);
            }
            Some(Kind::App(key)) => {
                let Some((label, ids)) = self.deskbar.members.get(&key).cloned() else { return };
                self.shell.open_window_menu(&label, ids, at, out);
            }
            Some(Kind::NetHost {
                domain,
                host,
                blocked,
            }) => {
                self.shell
                    .open_network_host_menu(&domain, &host, blocked, at, out);
            }
            _ => {
                let n = self.space.elements().count() + self.shell.hidden.len();
                self.shell.open_desktop_menu(n, at, out);
            }
        }
    }

    fn window_by_id(&self, id: &str) -> Option<Window> {
        let hidden = self.shell.hidden.iter().map(|(w, _)| w);
        self.space.elements().chain(hidden).find(|w| win_key(w).as_deref() == Some(id)).cloned()
    }

    /// The ids of every window of registry app `app`, visible or hidden, the way the Deskbar groups them:
    /// by the app the launch domain was made for, else by the app id the client claims.
    pub fn app_window_ids(&self, app: &str) -> Vec<String> {
        let want = app_hash(app);
        let hidden = self.shell.hidden.iter().map(|(w, _)| w);
        self.space
            .elements()
            .chain(hidden)
            .filter(|w| {
                let by_domain = self.deskbar_peer(w).is_some_and(|p| launch_hash(&p.name) == Some(want.as_str()));
                let claimed = w.toplevel().is_some_and(|t| {
                    smithay::wayland::compositor::with_states(t.wl_surface(), |s| {
                        s.data_map.get::<XdgToplevelSurfaceData>().and_then(|d| d.lock().ok()).is_some_and(|d| d.app_id.as_deref() == Some(app))
                    })
                });
                by_domain || claimed
            })
            .filter_map(win_key)
            .collect()
    }

    /// Bring `ids` to the front in the order given and focus the last. A window Show Desktop put away comes back
    /// where it was first. Ids that no longer name a window are skipped.
    pub fn raise_windows(&mut self, ids: &[String]) {
        let mut last = None;
        for id in ids {
            let Some(w) = self.window_by_id(id) else { continue };
            if let Some(i) = self.shell.hidden.iter().position(|(h, _)| *h == w) {
                let (w, at) = self.shell.hidden.remove(i);
                self.space.map_element(w.clone(), at, false);
                // A user can restore one app directly from the Deskbar while
                // the rest stay hidden. It must become visible immediately.
                self.fx.desktop_hidden = false;
                self.fx.desktop_transition = None;
            }
            self.space.raise_element(&w, true);
            last = Some(w);
        }
        if let Some(w) = last {
            self.focus_and_activate(&w);
        }
    }

    /// Ask each of `ids` to close. A request: a client that ignores it keeps its window, and nothing here forces it.
    pub fn close_windows(&mut self, ids: &[String]) {
        for id in ids {
            if let Some(w) = self.window_by_id(id) {
                tracing::info!("deskbar: close requested of window {id}");
                self.close_window(&w);
            }
        }
    }

    /// Hide every window, or, when some are hidden, bring them back in their old stacking order.
    pub fn toggle_desktop(&mut self) {
        if !self.shell.hidden.is_empty() {
            let back = std::mem::take(&mut self.shell.hidden);
            tracing::info!("desktop: restoring {} window(s)", back.len());
            let mut top = None;
            for (w, at) in back {
                self.space.map_element(w.clone(), at, false);
                top = Some(w);
            }
            if let Some(w) = top {
                self.focus_and_activate(&w);
            }
            return;
        }
        let wins: Vec<Window> = self.space.elements().filter(|w| !w.x11_surface().is_some_and(|x| x.is_override_redirect())).cloned().collect();
        tracing::info!("desktop: hiding {} window(s)", wins.len());
        for w in wins {
            let at = self.space.element_location(&w).unwrap_or_default();
            self.space.unmap_elem(&w);
            w.set_activated(false);
            crate::xwayland::send_pending(&w);
            self.shell.hidden.push((w, at));
        }
        let serial = smithay::utils::SERIAL_COUNTER.next_serial();
        self.seat.get_keyboard().unwrap().set_focus(self, Option::<smithay::reexports::wayland_server::protocol::wl_surface::WlSurface>::None, serial);
    }
}

/// The app-id hash inside a launch domain's name, or None if it is not one.
///
/// `win-<prefix>-<hash>-<random>`. The hash is taken as the second-to-last dash-separated
/// field rather than the second, because a sanitised app prefix may itself contain dashes.
fn launch_hash(name: &str) -> Option<&str> {
    let rest = name.strip_prefix("win-")?;
    let mut it = rest.rsplitn(3, '-');
    let _rand = it.next()?;
    let hash = it.next()?;
    let _pre = it.next()?; // must exist: three fields after "win-"
    (hash.len() == 8 && hash.bytes().all(|b| b.is_ascii_hexdigit())).then_some(hash)
}

/// The same eight hex digits the controller puts in a domain name: `sha256(app id)[0..4]`.
fn app_hash(app_id: &str) -> String {
    crate::trusted::sign::sha256(app_id.as_bytes())[..4].iter().map(|b| format!("{b:02x}")).collect()
}

#[cfg(test)]
mod label_tests {
    use super::{app_hash, launch_hash};

    /// The hashes are the ones a running controller actually produced, copied from a live
    /// desktop log. If `LaunchDomainName` ever changes how it hashes, this fails and says so
    /// rather than the Deskbar quietly going back to showing raw app ids.
    #[test]
    fn a_domain_name_identifies_its_app_exactly() {
        for (id, dom) in [
            ("org.aurora.haiku.controls", "win-controls-d6f8c2d7-512b89"),
            ("org.aurora.haiku.kitchensink", "win-kitchens-b3424d13-5f585f"),
            ("org.aurora.haiku.layout", "win-layout-1ed0449b-aa4352"),
        ] {
            assert_eq!(launch_hash(dom), Some(app_hash(id).as_str()), "{dom}");
        }
    }

    /// Why the hash and not the prefix: the prefix is truncated to eight characters, so
    /// "kitchensink" and a hypothetical "kitchenside" would both read "kitchens". The hash
    /// separates them, which is the whole reason the prefix is not used for matching.
    #[test]
    fn the_truncated_prefix_is_ambiguous_and_the_hash_is_not() {
        let (a, b) = ("org.aurora.haiku.kitchensink", "org.aurora.haiku.kitchenside");
        assert_ne!(app_hash(a), app_hash(b));
        // both would be spelled with the same eight-character prefix
        assert_eq!(&a[17..25], &b[17..25]);
    }

    #[test]
    fn a_prefix_containing_dashes_still_parses() {
        // "win-" + "my-app" + hash + random: the hash is the second-to-last field, not the second
        assert_eq!(launch_hash("win-my-app-d6f8c2d7-512b89"), Some("d6f8c2d7"));
    }

    #[test]
    fn anything_that_is_not_a_launch_domain_is_refused() {
        for n in [
            "",
            "win-",
            "win-controls-512b89",          // no hash field
            "win-controls-NOTAHEX0-512b89", // not hex
            "win-controls-d6f8c2d-512b89",  // seven digits
            "a11y-beta-334372-8765857d",    // some other domain's name
            "controls-d6f8c2d7-512b89",     // no win- prefix
        ] {
            assert_eq!(launch_hash(n), None, "{n:?}");
        }
    }
}

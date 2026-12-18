#![allow(irrefutable_let_patterns)]

mod handlers;

mod atlas_panel_fx;
mod capture;
mod cursor;
mod clipboard;
mod deskbar;
mod dnd;
mod drm;
mod fx;
mod grabs;
mod headless;
mod indicator;
mod render;
mod scale;
mod input;
mod peer;
mod persist;
mod shell;
mod state;
mod stats;
mod text;
mod trusted;
mod windeco;
mod winit;
mod xwayland;

use smithay::reexports::{calloop::EventLoop, wayland_server::Display};
pub use state::Aurora;

fn main() -> Result<(), Box<dyn std::error::Error>> {
    init_logging();

    // parse_args before anything opens a socket: the DRM checks below must be
    // able to fail without having started a wayland display.
    let args = parse_args();
    // This private marker tells host-app children whether DISPLAY belongs to Aurora or
    // to the outer desktop. Never trust a value inherited from the parent session.
    unsafe { std::env::remove_var("AURORA_NESTED_X11_DISPLAY") };
    // The probe reads connectors and exits. It takes no seat and opens no socket, which is the
    // point: it can run from inside a desktop session, where --drm cannot.
    if let Some(card) = &args.probe_drm {
        if let Err(e) = drm::probe(card.as_deref()) {
            fail(&format!("--probe-drm: {e}"));
        }
        return Ok(());
    }
    if args.drm.is_some() && args.headless.is_some() {
        fail("--drm and --headless are mutually exclusive: --drm drives a real display and input devices, --headless has none");
    }
    // Everything the DRM backend needs from the system is checked here, before
    // sockets are opened or anything else starts.
    let drm_prepared = match &args.drm {
        Some(card) => Some(drm::prepare(card.as_deref()).unwrap_or_else(|e| fail(&e))),
        None => None,
    };
    let mut event_loop: EventLoop<'static, Aurora> = EventLoop::try_new()?;

    let display: Display<Aurora> = Display::new()?;

    let mut state = Aurora::new(&mut event_loop, display);

    if args.test_input.is_some() && args.headless.is_none() {
        return Err("--test-input is a test affordance that exists only with --headless (no input device); refusing".into());
    }
    state.fx = fx::Fx::new(args.theme.clone().or_else(default_theme_dir));
    state.fx.preload_theme();
    state.shell.legacy_scene = args.legacy_scene;
    state.shell.freeze_time = args.freeze_time;
    state.shell.registry = shell::apps::Registry::new(args.bus_socket.clone());
    state.shell.aurora_bin = crate::shell::resolve_launcher(args.aurora_bin.as_deref());
    state.shell.atlas_bin = crate::shell::resolve_atlas(args.atlas_bin.as_deref());
    state.shell.inventory_bin = crate::shell::resolve_inventory(args.inventory_bin.as_deref());
    // A descriptor the header cannot draw is refused here, at startup: a guessed
    // header would claim a surface the compositor did not understand. One per
    // app, because each band is bound to a window and `app` names it.
    for p in &args.surface_header {
        if let Err(e) = state.shell.set_surface_header(p) {
            fail(&format!("--surface-header {}: {e}", p.display()));
        }
    }
    state.apply_input_config();
    state.trusted.dump_path = args.dump_overlay.clone();
    if let Some(uids) = args.trusted_uids.clone() {
        state.trusted.allow.uids = uids;
    }
    state.trusted.allow.deny_prefixes = args.deny_cgroups.clone();
    state.trusted.bus_sock = args.bus_socket.clone();
    if let Some(p) = &args.bus_socket {
        indicator::bus::spawn(&event_loop.handle(), p.clone());
        state.indicator.watching = true;
        deskbar::feed::spawn(&event_loop.handle(), p.clone());
        state.deskbar.watching = true;
    }
    match &args.bus_socket {
        Some(p) => eprintln!("aurora-compositor: domain claims are checked against busd at {}", p.display()),
        None => eprintln!("aurora-compositor: WARNING: no --bus-socket / AURORA_BUS_SOCK: every domain claim will show as UNVERIFIED (unknown), and the capability indicator has nothing to learn grants from, so it will NEVER light"),
    }
    let kp = trusted::sign::key_path();
    match trusted::sign::load_key(&kp, true) {
        Ok(k) => {
            state.trusted.sign_key = Some(k);
            eprintln!("aurora-compositor: replies are signed with {} (anything that can read it can forge a reply)", kp.display());
        }
        Err(e) => eprintln!("aurora-compositor: WARNING: approval key {} unusable ({e}): replies are unsigned and the controller will refuse them", kp.display()),
    }
    let tsock = args.trusted_socket.clone().unwrap_or_else(default_trusted_socket);
    match trusted::socket::listen(&event_loop.handle(), &tsock) {
        Ok(()) => println!(
            "aurora-compositor: trusted socket {} (uids {:?}, refusing peers in cgroup component {:?})",
            tsock.display(), state.trusted.allow.uids, state.trusted.allow.deny_components
        ),
        Err(e) => eprintln!("aurora-compositor: WARNING: no trusted socket, approvals cannot be drawn: {e}"),
    }
    if let Some(p) = &args.test_input {
        trusted::testinput::listen(&event_loop.handle(), p)?;
        eprintln!("aurora-compositor: WARNING: --test-input {}: keyboard injection ENABLED (headless only; no real input device exists in this process)", p.display());
    }
    if let Some(p) = &args.frame_stats {
        match stats::Stats::create(p) {
            Ok(st) => {
                state.stats = Some(st);
                state.fx.phases.enabled = true;
                eprintln!("aurora-compositor: WARNING: --frame-stats {}: per-frame timings are written to a file, and the effects pass blocks the CPU on the GPU at each phase end to time it (diagnostic: slightly slower than a normal run)", p.display());
            }
            Err(e) => eprintln!("aurora-compositor: WARNING: --frame-stats {}: cannot create the file ({e}); no timings will be recorded", p.display()),
        }
    }
    if let Some(p) = &args.state_file {
        let (ps, note) = persist::Persist::open(p, std::time::Instant::now());
        eprintln!("aurora-compositor: layout memory {}: {note}", p.display());
        state.persist = Some(ps);
    }
    if let Some(p) = &args.dump_overlay {
        eprintln!("aurora-compositor: WARNING: --dump-overlay {}: the overlay will be written to a file (demo/test only)", p.display());
    }

    // Open a Wayland/X11 window for our nested compositor
    match (args.headless, drm_prepared) {
        (Some((w, h)), _) => crate::headless::init_headless(&mut event_loop, &mut state, w, h, args.scale.unwrap_or(1.0), &args.extra_outputs)?,
        (None, Some(p)) => crate::drm::init_drm(&mut event_loop, &mut state, p, args.scale)
            .unwrap_or_else(|e| fail(&e.to_string())),
        (None, None) => crate::winit::init_winit(&mut event_loop, &mut state)?,
    }

    // The host clipboard bridge. Before WAYLAND_DISPLAY is repointed at Aurora's own socket below,
    // and only with a window on a host: headless and DRM have none, and in a user's session
    // WAYLAND_DISPLAY still names their real compositor.
    let clip = if args.no_host_clipboard {
        clipboard::Choice::Disabled
    } else if let Some(d) = args.host_clipboard_display.clone() {
        clipboard::Choice::Display(d)
    } else if args.headless.is_some() {
        clipboard::Choice::NoHost("headless has no host")
    } else if args.drm.is_some() {
        clipboard::Choice::NoHost("--drm has no host compositor")
    } else {
        clipboard::Choice::Env
    };
    clipboard::start(&mut state, &event_loop.handle(), clip);

    // The host drag-and-drop bridge: same rules as the clipboard's, but it listens on winit's own
    // connection (a drag is only delivered to the client that owns the surface).
    let dnd_choice = if args.no_host_dnd {
        dnd::Choice::Disabled
    } else if let Some(d) = args.host_dnd_display.clone() {
        dnd::Choice::StandIn(d)
    } else if args.headless.is_some() {
        dnd::Choice::NoHost("headless has no host")
    } else if args.drm.is_some() {
        dnd::Choice::NoHost("--drm has no host compositor")
    } else if let Some(d) = state.host_display {
        dnd::Choice::Winit { display: d, surface: state.host_surface }
    } else {
        dnd::Choice::NoHost("the host window is not a Wayland window")
    };
    state.drop_socket = args.drop_socket.clone().unwrap_or_else(default_drop_socket);
    dnd::start(&mut state, &event_loop.handle(), dnd_choice);

    // One timer for every backend, installed after the backend so it cannot be
    // lost by a backend that forgets to honour it. Headless has no window to
    // close and no VT to switch, so without this it only ever stops by being
    // killed, and the clean shutdown path is unreachable.
    if let Some(d) = args.quit_after {
        eprintln!("aurora-compositor: --quit-after: quitting by itself in {d:?}");
        event_loop.handle().insert_source(
            smithay::reexports::calloop::timer::Timer::from_duration(d),
            |_, _, state: &mut Aurora| {
                tracing::info!("--quit-after elapsed; stopping the event loop");
                state.loop_signal.stop();
                smithay::reexports::calloop::timer::TimeoutAction::Drop
            },
        )?;
    }


    // One frame, written once, on whatever backend is running. --test-input exists only with
    // --headless, so without this a --drm run can only be reported in words.
    if let Some((path, secs)) = args.dump_frame.clone() {
        eprintln!("aurora-compositor: --dump-frame: writing {} after {secs}s", path.display());
        event_loop.handle().insert_source(
            smithay::reexports::calloop::timer::Timer::from_duration(std::time::Duration::from_secs(secs)),
            move |_, _, state: &mut Aurora| {
                tracing::info!("--dump-frame: asking for a frame at {}", path.display());
                state.indicator.dump = Some(path.clone());
                smithay::reexports::calloop::timer::TimeoutAction::Drop
            },
        )?;
    }

    // Set WAYLAND_DISPLAY to our socket name, so child processes connect to Aurora rather
    // than the host compositor
    unsafe { std::env::set_var("WAYLAND_DISPLAY", &state.socket_name) };

    // Publish the socket path where the controller looks for it, so a domain granted
    // device:wayland gets the real socket bind-mounted in. THIS FILE IS THE ANSWER to
    // "where is Aurora's Wayland socket": the compositor is its only writer, and
    // everything that needs the socket -- the controller, the demos, the test harness --
    // waits for this file and reads it. Nothing parses a log line for it.
    //
    // The controller reads AURORA_WAYLAND, else $XDG_RUNTIME_DIR/aurora/display
    // (adapter/linux/internal/dom.WaylandSocket). `aurora-up` used to write that file as
    // well, so anything that started the compositor another way -- `make desktop` does,
    // because winit needs the HOST's XDG_RUNTIME_DIR to open a window -- left it absent.
    // Every dock launch then succeeded, the app ran, found no socket, mapped no window,
    // and the only symptom was a window that never appeared.
    //
    // The socket name is chosen here, at runtime, by new_auto(). So this is the one place
    // that can state it without a launcher having to remember to, which is what made the
    // same mistake twice: the approval keys had it too (see the Makefile's comment).
    // `--display-file` is therefore NOT optional: it defaults to
    // $XDG_RUNTIME_DIR/aurora/display, so there is no way to start a compositor that
    // publishes nothing. Forgetting the flag can now only put the file in the wrong
    // runtime dir, which is a visible failure, not a silent one.
    {
        // The ABSOLUTE path, not the bare socket name. The first version of this wrote the
        // name, which is what `aurora-up` used to write -- and that only works because
        // aurora-up's compositor and controller share one XDG_RUNTIME_DIR. Under `make
        // desktop` they deliberately do not: the compositor needs the HOST's so winit can
        // open a window, while the controller runs under $RUN/xdg. The controller resolved
        // "wayland-1" against its own runtime dir, looked for $RUN/xdg/wayland-1, and found
        // nothing -- the same silent no-window failure, one layer in. A bare socket name
        // means nothing between two processes that disagree about where runtime files live.
        let p = &args.display_file;
        let abs = std::env::var_os("XDG_RUNTIME_DIR")
            .map(|d| std::path::PathBuf::from(d).join(&state.socket_name))
            .unwrap_or_else(|| std::path::PathBuf::from(&state.socket_name));
        let r = std::fs::create_dir_all(p.parent().unwrap_or(std::path::Path::new("/")))
            .and_then(|_| std::fs::write(p, format!("{}\n", abs.display())));
        match r {
            Ok(()) => println!("aurora-compositor: display file {} -> {}", p.display(), abs.display()),
            // Not fatal: the desktop is still usable, only domain apps cannot reach it.
            Err(e) => eprintln!("aurora-compositor: WARNING: --display-file {}: {e}; a domain granted device:wayland will find no socket and its windows will never appear", p.display()),
        }
    }

    // Kept for a human reading a log, and for that only: nothing parses this line any
    // more. The display file above is the machine-readable answer.
    println!(
        "aurora-compositor: socket {}",
        state.socket_name.to_string_lossy()
    );

    if args.xwayland {
        match state.start_xwayland(event_loop.handle()) {
            Ok(n) => {
                unsafe { std::env::set_var("AURORA_NESTED_X11_DISPLAY", format!(":{n}")) };
                println!("aurora-compositor: xwayland DISPLAY=:{n}");
            }
            Err(e) => eprintln!(
                "aurora-compositor: WARNING: --xwayland: cannot start Xwayland ({e}); X11 clients will not run"
            ),
        }
    }

    // Optionally spawn a client (-c CMD)
    // Spawn a test client, that will run under Aurora
    spawn_client();

    // The nested backend polls host events on its own calloop timer. Let the
    // loop sleep until a real source is ready instead of adding a second 60 Hz
    // wakeup on top of that timer.
    event_loop.run(None, &mut state, move |state| {
        // Replies must not wait for a redraw: with the host window hidden or
        // occluded no Redraw arrives, and a client would block in its first
        // roundtrip.
        let _ = state.display_handle.flush_clients();
        // The surface header hangs off the window it describes
        // (src/shell/header.rs), so the shell needs this turn's window frames.
        // This is the earliest point main can see the `Space`; widening
        // `Shell::prepare` instead would touch the frame path
        // (`fx::render_scene`), which is not this feature's to change. The cost
        // is that a band can trail a move by one composed frame.
        state.shell.note_windows(&state.space);
    })?;

    // The loop has stopped: a window close, a VT quit, or --quit-after.
    //
    // Then leave without running libc's exit handlers. NVIDIA's EGL driver
    // registers one that logs, the log goes to the EGL debug callback Smithay
    // installed, and that callback reads a thread_local Rust has already
    // destroyed -- so a clean shutdown printed six copies of "cannot access a
    // Thread Local Storage value during or after destruction: AccessError"
    // after the last frame. Harmless (the exit code was still 0) but it buried
    // whatever a real shutdown error would have said. Diagnosed from the
    // backtrace: __run_exit_handlers -> smithay::backend::egl::ffi::egl_debug_log
    // -> LocalKey::with -> panic_access_error.
    //
    // So: do our own cleanup explicitly, flush, and _exit. Anything that must
    // happen at shutdown has to happen above this line, not in a Drop impl.
    // The placement memory writes only after the layout has been still for
    // 400 ms, so a clean quit inside that window would drop the last move.
    if let Some(p) = state.persist.as_mut() {
        p.flush();
    }
    drop(state);
    use std::io::Write;
    let _ = std::io::stdout().flush();
    let _ = std::io::stderr().flush();
    unsafe { libc::_exit(0) }
}

/// A startup refusal: the message, plainly, and a failing exit. Not an `Error:
/// "..."` Debug dump, which would escape the newlines in the advice.
fn fail(msg: &str) -> ! {
    eprintln!("aurora-compositor: {}", msg.trim_start_matches("aurora-compositor: "));
    std::process::exit(1)
}

fn init_logging() {
    if let Ok(env_filter) = tracing_subscriber::EnvFilter::try_from_default_env() {
        tracing_subscriber::fmt().with_writer(std::io::stderr).with_env_filter(env_filter).init();
    } else {
        tracing_subscriber::fmt().with_writer(std::io::stderr).init();
    }
}

struct Args {
    /// `--headless[=WxH]`: no host window; offscreen output of this size.
    headless: Option<(i32, i32)>,
    /// `--drm[=CARD]`: DRM/KMS + libinput on a bare TTY. `Some(None)` picks the GPU.
    drm: Option<Option<std::path::PathBuf>>,
    /// `--quit-after SECS`: stop the event loop by itself, on any backend. For
    /// a first run on hardware that could leave you with no way back, and for
    /// exercising the clean shutdown path, which otherwise only a window close
    /// can reach.
    quit_after: Option<std::time::Duration>,
    /// `--dump-frame PATH[,SECONDS]`: write the compositor's own frame once, SECONDS after
    /// start. Works on every backend, which is the point: on DRM there is no --test-input and
    /// so no other way to get a picture of what a real display was actually showing.
    dump_frame: Option<(std::path::PathBuf, u64)>,
    command: Option<String>,
    trusted_socket: Option<std::path::PathBuf>,
    trusted_uids: Option<Vec<u32>>,
    bus_socket: Option<std::path::PathBuf>,
    deny_cgroups: Vec<String>,
    test_input: Option<std::path::PathBuf>,
    dump_overlay: Option<std::path::PathBuf>,
    /// `--surface-header PATH`: a surface descriptor (contracts/surface) to draw
    /// a header from. Repeatable, one per app: each band is bound to the window
    /// whose `app_id` its descriptor names. A fixture path until descriptors
    /// arrive over the bus; parsing is the same either way.
    surface_header: Vec<std::path::PathBuf>,
    theme: Option<std::path::PathBuf>,
    legacy_scene: bool,
    freeze_time: bool,
    /// `--probe-drm[=CARD]`: read the connectors and exit, without taking DRM master.
    probe_drm: Option<Option<std::path::PathBuf>>,
    /// Extra headless outputs beyond the first, from `--headless=WxH,WxH`.
    extra_outputs: Vec<(i32, i32)>,
    /// `--scale F`: the output scale for headless (winit reads the host's).
    scale: Option<f64>,
    aurora_bin: Option<String>,
    /// `--atlas PATH`: where Atlas is (else resolved from PATH / the dev layout).
    atlas_bin: Option<String>,
    /// `--launcher-app PATH`: the aurora-launcher inventory app.
    inventory_bin: Option<String>,
    /// `--frame-stats PATH`: write per-frame timings (diagnostic; makes the effects pass block on the GPU at phase ends).
    frame_stats: Option<std::path::PathBuf>,
    /// `--xwayland`: start Xwayland and export `DISPLAY`.
    xwayland: bool,
    /// `--state-file PATH`: remember where windows were and put them back after a restart.
    state_file: Option<std::path::PathBuf>,
    /// `--display-file PATH`: where to publish the compositor's Wayland socket.
    /// Never optional -- it defaults to `default_display_file()`, because every
    /// launcher that could forget it has already forgotten it once.
    display_file: std::path::PathBuf,
    /// `--no-host-clipboard`: do not bridge copy/paste to the host.
    no_host_clipboard: bool,
    /// `--host-clipboard-display NAME`: bridge to this host socket instead of `WAYLAND_DISPLAY` (test affordance: a second Aurora can stand in for the host).
    host_clipboard_display: Option<std::ffi::OsString>,
    /// `--no-host-dnd`: do not bridge drag and drop from the host.
    no_host_dnd: bool,
    /// `--host-dnd-display NAME`: open a stand-in window on this host socket and bridge drags to it (test affordance).
    host_dnd_display: Option<std::ffi::OsString>,
    /// `--drop-socket PATH|none`: where the controller takes file-drop grants (default `$AURORA_DROP_SOCK`, else
    /// `$XDG_RUNTIME_DIR/aurora-drop.sock`). `None` inside is "none": a file dropped on a domain's app is refused, as before.
    drop_socket: Option<Option<std::path::PathBuf>>,
}

/// The repo's theme directory, if this binary runs from its build tree.
fn default_theme_dir() -> Option<std::path::PathBuf> {
    let d = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../contracts/theme");
    d.is_dir().then_some(d)
}

fn default_trusted_socket() -> std::path::PathBuf {
    let dir = std::env::var_os("XDG_RUNTIME_DIR").map(std::path::PathBuf::from).unwrap_or_else(|| "/tmp".into());
    dir.join("aurora-trusted.sock")
}

/// Where the socket path is published when `--display-file` is not given.
///
/// There is no "not given" case any more, which is the point: see the long note
/// at the write site. A launcher that forgets the flag now publishes to the
/// runtime dir the controller looks in by default, which is right whenever the
/// two share one XDG_RUNTIME_DIR -- and when they deliberately do not (`make
/// desktop`), the flag says so.
fn default_display_file() -> std::path::PathBuf {
    let dir = std::env::var_os("XDG_RUNTIME_DIR")
        .map(std::path::PathBuf::from)
        .unwrap_or_else(|| "/tmp".into());
    dir.join("aurora").join("display")
}

fn default_drop_socket() -> Option<std::path::PathBuf> {
    if let Some(s) = std::env::var_os("AURORA_DROP_SOCK").filter(|v| !v.is_empty()) {
        return Some(s.into());
    }
    let dir = std::env::var_os("XDG_RUNTIME_DIR").map(std::path::PathBuf::from).unwrap_or_else(|| "/tmp".into());
    Some(dir.join("aurora-drop.sock"))
}

fn parse_args() -> Args {
    let mut args = Args {
        probe_drm: None,
        extra_outputs: vec![],
        headless: None,
        drm: None,
        quit_after: None,
        dump_frame: None,
        command: None,
        trusted_socket: None,
        trusted_uids: None,
        bus_socket: std::env::var_os("AURORA_BUS_SOCK")
            .filter(|v| !v.is_empty())
            .map(Into::into),
        deny_cgroups: vec![],
        test_input: None,
        dump_overlay: None,
        surface_header: vec![],
        theme: None,
        legacy_scene: false,
        freeze_time: false,
        scale: None,
        aurora_bin: None,
        atlas_bin: None,
        inventory_bin: None,
        frame_stats: None,
        xwayland: false,
        state_file: None,
        display_file: default_display_file(),
        no_host_clipboard: false,
        host_clipboard_display: None,
        no_host_dnd: false,
        host_dnd_display: None,
        drop_socket: None,
    };
    let mut it = std::env::args().skip(1);
    while let Some(a) = it.next() {
        match a.as_str() {
            "-c" | "--command" => args.command = it.next(),
            "--trusted-socket" => args.trusted_socket = it.next().map(Into::into),
            "--trusted-uid" => {
                let uid = it.next().and_then(|v| v.parse().ok()).expect("--trusted-uid wants a number");
                args.trusted_uids.get_or_insert_with(Vec::new).push(uid);
            }
            "--bus-socket" => args.bus_socket = it.next().map(Into::into),
            "--deny-cgroup" => args.deny_cgroups.extend(it.next()),
            "--test-input" => args.test_input = it.next().map(Into::into),
            "--theme" => args.theme = it.next().map(Into::into),
            "--dump-overlay" => args.dump_overlay = it.next().map(Into::into),
            "--surface-header" => {
                let p = it.next().map(Into::into).expect("--surface-header wants a path");
                args.surface_header.push(p);
            }
            "--xwayland" => args.xwayland = true,
            "--no-host-clipboard" => args.no_host_clipboard = true,
            "--host-clipboard-display" => args.host_clipboard_display = it.next().map(Into::into),
            "--no-host-dnd" => args.no_host_dnd = true,
            "--drop-socket" => args.drop_socket = it.next().map(|v| (v != "none").then(|| v.into())),
            "--host-dnd-display" => args.host_dnd_display = it.next().map(Into::into),
            "--legacy-scene" => args.legacy_scene = true,
            "--freeze-time" => args.freeze_time = true,
            "--scale" => args.scale = it.next().and_then(|v| v.parse().ok()).filter(|s: &f64| s.is_finite() && *s >= 0.5 && *s <= 8.0),
            "--aurora" => args.aurora_bin = it.next(),
            "--atlas" => args.atlas_bin = it.next(),
            "--launcher-app" => args.inventory_bin = it.next(),
            "--state-file" => args.state_file = it.next().map(Into::into),
            "--display-file" => {
                args.display_file = it
                    .next()
                    .map(Into::into)
                    .expect("--display-file wants a path");
            }
            "--frame-stats" => args.frame_stats = it.next().map(Into::into),
            "--drm" => args.drm = Some(None),
            s if s.starts_with("--drm=") => args.drm = Some(Some(s["--drm=".len()..].into())),
            "--dump-frame" => {
                let v = it.next().unwrap_or_default();
                let (p, secs) = match v.split_once(',') {
                    Some((p, s)) => (p.to_string(), s.parse::<u64>().unwrap_or(5)),
                    None => (v, 5),
                };
                args.dump_frame = Some((std::path::PathBuf::from(p), secs));
            }
            "--quit-after" => {
                let secs: u64 = it.next().and_then(|v| v.parse().ok()).filter(|s| *s > 0).expect("--quit-after wants a number of seconds");
                args.quit_after = Some(std::time::Duration::from_secs(secs));
            }
            "--probe-drm" => args.probe_drm = Some(None),
            s if s.starts_with("--probe-drm=") => args.probe_drm = Some(Some(s["--probe-drm=".len()..].into())),
            "--headless" => args.headless = Some((1280, 800)),
            // `--headless=WxH` or `WxH,WxH`: more than one size makes more than one output,
            // laid out left to right. This is how multi-monitor is exercised without two
            // monitors -- the DRM backend will enumerate real connectors, but the logic that
            // has to be right (per-output rendering, where a window is, which output owns the
            // dock) is the same either way.
            s if s.starts_with("--headless=") => {
                let spec = &s["--headless=".len()..];
                let mut extra: Vec<(i32, i32)> = vec![];
                for part in spec.split(',').skip(1) {
                    if let Some((w, h)) = part.split_once('x') {
                        if let (Ok(w), Ok(h)) = (w.parse::<i32>(), h.parse::<i32>()) {
                            extra.push((w, h));
                        }
                    }
                }
                args.extra_outputs = extra;
                let dims = spec.split(',').next().unwrap_or("").split_once('x');
                let parsed = dims.and_then(|(w, h)| Some((w.parse().ok()?, h.parse().ok()?)));
                args.headless = Some(parsed.unwrap_or_else(|| {
                    eprintln!("aurora-compositor: bad --headless size, want WxH; using 1280x800");
                    (1280, 800)
                }));
            }
            other => eprintln!("aurora-compositor: ignoring unknown argument {other}"),
        }
    }
    args
}

fn spawn_client() {
    if let Some(command) = parse_args().command {
        std::process::Command::new(command).spawn().ok();
    }
}

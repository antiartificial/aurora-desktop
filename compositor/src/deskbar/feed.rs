//! The Deskbar's one connection to busd: how it learns which hosts a domain has connected to.
//!
//! It is the indicator's bus client (`indicator/bus.rs`) with a different list of topics: a thread,
//! never the render loop, holds a session-socket connection subscribed to `net.conn` and `net.summary`,
//! replays a short stretch of the bus log so a compositor that starts mid-run is not blind, and sends
//! the model's whole state to the loop through a channel whenever it changes. The session socket is
//! the only one that may read `net.` (a domain connection is refused system namespaces, decision 0015),
//! and the compositor is the user's own process, so it is the connection class `verify.rs` already uses.
//!
//! Why not share the indicator's thread: it reconciles against `bus.inspect@v1` and stops watching when
//! nothing is held; this one has no handles to reconcile and must stay subscribed. Two small threads
//! that each do one thing were judged simpler than one that does both.

use std::{
    io::{BufRead, BufReader, Write},
    os::unix::net::UnixStream,
    path::PathBuf,
    time::Duration,
};

use serde_json::{Value, json};
use smithay::reexports::calloop::{LoopHandle, channel};

use super::model::{
    ActiveInvoke, INVOKE_CANCELLED, INVOKE_COMPLETED, INVOKE_FAILED, INVOKE_STARTED, InvokeModel,
    NET_CONN, NET_SUMMARY, Net, NetModel, PROVENANCE_CREATED,
};
use crate::{Aurora, trusted::verify};

const RETRY: Duration = Duration::from_secs(1);
/// How far back the log is replayed at connect. The proxy's counters are per run and a summary leaves
/// every 30 s, so this is long enough to cover a compositor restart and short enough that a domain that
/// ran this morning is not painted onto an app that started a minute ago.
const REPLAY_SINCE: &str = "15m";

const TOPICS: [&str; 7] = [
    NET_CONN,
    NET_SUMMARY,
    INVOKE_STARTED,
    INVOKE_CANCELLED,
    INVOKE_COMPLETED,
    INVOKE_FAILED,
    PROVENANCE_CREATED,
];

#[derive(Clone, Debug, PartialEq, Eq, Default)]
pub struct Snapshot {
    pub net: Net,
    pub invokes: Vec<ActiveInvoke>,
}

pub fn spawn(handle: &LoopHandle<'static, Aurora>, sock: PathBuf) {
    let (tx, rx) = channel::channel::<Snapshot>();
    let _ = handle.insert_source(rx, |ev, _, state| {
        if let channel::Event::Msg(s) = ev {
            tracing::info!(
                "deskbar: bus snapshot up={} domains={} invokes={}",
                s.net.up,
                s.net.domains.len(),
                s.invokes.len()
            );
            state.deskbar.net = s.net;
            state.deskbar.invokes = s.invokes;
            state.request_winit_redraw();
        }
    });
    let _ = std::thread::Builder::new().name("deskbar-bus".into()).spawn(move || run(sock, tx));
}

fn run(sock: PathBuf, tx: channel::Sender<Snapshot>) {
    let mut net_model = NetModel::default();
    let mut invoke_model = InvokeModel::default();
    let mut last: Option<Snapshot> = None;
    let mut send = |net_model: &NetModel, invoke_model: &InvokeModel, up: bool| {
        let snap = Snapshot {
            net: Net { domains: net_model.domains(), up },
            invokes: invoke_model.active(),
        };
        if last.as_ref() != Some(&snap) {
            last = Some(snap.clone());
            let _ = tx.send(snap);
        }
    };
    loop {
        match session(&sock, &mut net_model, &mut invoke_model, &mut |n, iv| send(n, iv, true)) {
            Ok(()) => {}
            Err(e) => tracing::warn!("deskbar: bus session ended: {e}"),
        }
        send(&net_model, &invoke_model, false);
        std::thread::sleep(RETRY);
    }
}

fn session(
    sock: &PathBuf,
    net_model: &mut NetModel,
    invoke_model: &mut InvokeModel,
    publish: &mut dyn FnMut(&NetModel, &InvokeModel),
) -> Result<(), String> {
    let s = UnixStream::connect(sock).map_err(|e| format!("connect {}: {e}", sock.display()))?;
    for (i, t) in TOPICS.iter().enumerate() {
        let req = json!({"id": format!("sub{i}"), "kind": "request", "to": "bus", "verb": "bus.subscribe@v1", "payload": {"topic": t}});
        (&s).write_all(format!("{req}\n").as_bytes()).map_err(|e| format!("subscribe: {e}"))?;
    }
    // Subscribed first, replayed second: an event between the two arrives twice, and the models drop duplicates by id.
    for t in [NET_CONN, NET_SUMMARY] {
        let q = json!({"topic": t, "since": REPLAY_SINCE, "limit": 5000});
        if let Ok(log) = verify::call(sock, "bus.log@v1", Some(q)) {
            for m in log["messages"].as_array().into_iter().flatten() {
                net_model.apply(m);
            }
        }
    }
    let mut invoke_history: Vec<Value> = vec![];
    for t in [INVOKE_STARTED, INVOKE_CANCELLED, INVOKE_COMPLETED, INVOKE_FAILED, PROVENANCE_CREATED] {
        let q = json!({"topic": t, "since": REPLAY_SINCE, "limit": 5000});
        if let Ok(log) = verify::call(sock, "bus.log@v1", Some(q)) {
            invoke_history.extend(log["messages"].as_array().into_iter().flatten().cloned());
        }
    }
    invoke_history.sort_by(|a, b| a["ts"].as_str().unwrap_or("").cmp(b["ts"].as_str().unwrap_or("")));
    for m in &invoke_history {
        invoke_model.apply(m);
    }
    publish(net_model, invoke_model);
    let mut rd = BufReader::new(s.try_clone().map_err(|e| e.to_string())?);
    s.set_read_timeout(Some(Duration::from_millis(500))).ok();
    let mut line = String::new();
    loop {
        match rd.read_line(&mut line) {
            Ok(0) => return Err("bus closed the connection".into()),
            Ok(_) if line.ends_with('\n') => {
                if let Ok(env) = serde_json::from_str::<Value>(&line) {
                    let changed = net_model.apply(&env) | invoke_model.apply(&env);
                    if changed {
                        publish(net_model, invoke_model);
                    }
                }
                line.clear();
            }
            Ok(_) => {} // half a line; read_line keeps it in `line`
            Err(e) if matches!(e.kind(), std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut) => {}
            Err(e) => return Err(format!("read: {e}")),
        }
    }
}

//! Bounded, asynchronous video wallpaper decoder.
//!
//! ffmpeg writes raw RGBA frames to a pipe. The worker publishes only its
//! latest frame, so a slow compositor cannot build an unbounded frame queue.

use std::{
    io::Read,
    process::{Child, Command, ExitStatus, Stdio},
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, AtomicU32, Ordering},
    },
    thread,
    time::Duration,
};

#[derive(Clone)]
pub struct Frame {
    pub width: u32,
    pub height: u32,
    pub rgba: Vec<u8>,
}

#[derive(Default)]
struct Shared {
    latest: Option<Frame>,
    error: Option<String>,
}

pub struct Player {
    path: String,
    shared: Arc<Mutex<Shared>>,
    speed: Arc<AtomicU32>,
    stop: Arc<AtomicBool>,
    child: Arc<Mutex<Option<Child>>>,
}

impl Player {
    pub fn start(path: String, initial_speed: f32) -> Self {
        let shared = Arc::new(Mutex::new(Shared::default()));
        let speed = Arc::new(AtomicU32::new(initial_speed.clamp(0.0, 1.0).to_bits()));
        let stop = Arc::new(AtomicBool::new(false));
        let child = Arc::new(Mutex::new(None));
        let (worker_shared, worker_speed, worker_stop, worker_child) =
            (shared.clone(), speed.clone(), stop.clone(), child.clone());
        let worker_path = path.clone();
        if let Err(e) = thread::Builder::new()
            .name("wallpaper-video".into())
            .spawn(move || {
                decode(
                    worker_path,
                    worker_shared,
                    worker_speed,
                    worker_stop,
                    worker_child,
                );
            })
        {
            set_error(
                &shared,
                format!("cannot start wallpaper decoder worker: {e}"),
            );
        }
        Self {
            path,
            shared,
            speed,
            stop,
            child,
        }
    }

    pub fn path(&self) -> &str {
        &self.path
    }

    pub fn set_speed(&self, speed: f32) {
        self.speed
            .store(speed.clamp(0.0, 1.0).to_bits(), Ordering::Relaxed);
    }

    pub fn take_latest(&self) -> Option<Frame> {
        self.shared.lock().ok()?.latest.take()
    }

    pub fn take_error(&self) -> Option<String> {
        self.shared.lock().ok()?.error.take()
    }
}

impl Drop for Player {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
        kill_child(&self.child);
    }
}

fn decode(
    path: String,
    shared: Arc<Mutex<Shared>>,
    speed: Arc<AtomicU32>,
    stop: Arc<AtomicBool>,
    child_slot: Arc<Mutex<Option<Child>>>,
) {
    if stop.load(Ordering::Relaxed) {
        return;
    }
    let mut probe = match Command::new("ffprobe")
        .args([
            "-v",
            "error",
            "-protocol_whitelist",
            "file,pipe",
            "-select_streams",
            "v:0",
            "-show_entries",
            "stream=width,height,r_frame_rate",
            "-of",
            "csv=p=0",
        ])
        .arg(&path)
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .spawn()
    {
        Ok(child) => child,
        Err(e) => {
            set_error(
                &shared,
                format!("cannot inspect wallpaper video {path:?}: {e}"),
            );
            return;
        }
    };
    let Some(mut probe_stdout) = probe.stdout.take() else {
        let _ = probe.kill();
        let _ = probe.wait();
        set_error(&shared, "ffprobe did not provide output".into());
        return;
    };
    if !install_child(&child_slot, &stop, probe) {
        return;
    }
    let mut probe_output = Vec::new();
    let probe_read = probe_stdout.read_to_end(&mut probe_output);
    let probe_status = wait_child(&child_slot);
    if stop.load(Ordering::Relaxed) {
        return;
    }
    let (width, height, fps) = match probe_read.and_then(|_| {
        let status =
            probe_status.ok_or_else(|| std::io::Error::other("ffprobe process disappeared"))?;
        if !status.success() {
            return Err(std::io::Error::other("ffprobe failed"));
        }
        let s = String::from_utf8_lossy(&probe_output);
        let mut p = s.trim().split(',');
        let w = p
            .next()
            .and_then(|v| v.parse::<u32>().ok())
            .filter(|v| *v > 0)
            .ok_or_else(|| std::io::Error::other("invalid video width"))?;
        let h = p
            .next()
            .and_then(|v| v.parse::<u32>().ok())
            .filter(|v| *v > 0)
            .ok_or_else(|| std::io::Error::other("invalid video height"))?;
        let rate = p.next().unwrap_or("24/1");
        let mut pair = rate.split('/');
        let num = pair
            .next()
            .and_then(|v| v.parse::<f32>().ok())
            .unwrap_or(24.0);
        let den = pair
            .next()
            .and_then(|v| v.parse::<f32>().ok())
            .unwrap_or(1.0);
        Ok((w, h, (num / den).clamp(1.0, 120.0)))
    }) {
        Ok(v) => v,
        Err(e) => {
            set_error(
                &shared,
                format!("cannot inspect wallpaper video {path:?}: {e}"),
            );
            return;
        }
    };
    let mut child = match Command::new("ffmpeg")
        .args([
            "-nostdin",
            "-hide_banner",
            "-loglevel",
            "error",
            "-protocol_whitelist",
            "file,pipe",
            "-stream_loop",
            "-1",
            "-i",
        ])
        .arg(&path)
        .args([
            "-map",
            "0:v:0",
            "-an",
            "-sn",
            "-dn",
            "-vf",
            "format=rgba",
            "-f",
            "rawvideo",
            "pipe:1",
        ])
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .spawn()
    {
        Ok(c) => c,
        Err(e) => {
            set_error(
                &shared,
                format!("cannot start ffmpeg for wallpaper video: {e}"),
            );
            return;
        }
    };
    let Some(mut stdout) = child.stdout.take() else {
        set_error(&shared, "ffmpeg did not provide a video stream".into());
        let _ = child.kill();
        return;
    };
    let bytes = match (width as usize)
        .checked_mul(height as usize)
        .and_then(|n| n.checked_mul(4))
    {
        Some(n) if n <= 256 * 1024 * 1024 => n,
        _ => {
            set_error(
                &shared,
                "wallpaper video dimensions exceed the 256 MiB frame limit".into(),
            );
            let _ = child.kill();
            let _ = child.wait();
            return;
        }
    };
    if !install_child(&child_slot, &stop, child) {
        return;
    }
    let frame_delay = Duration::from_secs_f64(1.0 / fps as f64);
    let mut buf = vec![0u8; bytes];
    while !stop.load(Ordering::Relaxed) {
        if let Err(e) = stdout.read_exact(&mut buf) {
            if !stop.load(Ordering::Relaxed) {
                set_error(&shared, format!("wallpaper video decoder stopped: {e}"));
            }
            break;
        }
        if let Ok(mut s) = shared.lock() {
            let old = s.latest.replace(Frame {
                width,
                height,
                rgba: buf,
            });
            buf = old.map(|f| f.rgba).unwrap_or_else(|| vec![0; bytes]);
        }
        let mut elapsed = Duration::ZERO;
        while elapsed < frame_delay && !stop.load(Ordering::Relaxed) {
            let multiplier = f32::from_bits(speed.load(Ordering::Relaxed));
            if multiplier <= 0.0 {
                thread::sleep(Duration::from_millis(100));
                continue;
            }
            let wait = (frame_delay - elapsed).min(Duration::from_millis(10));
            thread::sleep(wait);
            elapsed += wait.mul_f64(multiplier as f64);
        }
    }
    terminate_child(&child_slot);
}

fn install_child(slot: &Mutex<Option<Child>>, stop: &AtomicBool, mut child: Child) -> bool {
    let Ok(mut active) = slot.lock() else {
        let _ = child.kill();
        let _ = child.wait();
        return false;
    };
    if stop.load(Ordering::Relaxed) {
        let _ = child.kill();
        let _ = child.wait();
        return false;
    }
    *active = Some(child);
    true
}

fn wait_child(slot: &Mutex<Option<Child>>) -> Option<ExitStatus> {
    let mut child = slot.lock().ok()?.take()?;
    child.wait().ok()
}

fn kill_child(slot: &Mutex<Option<Child>>) {
    if let Ok(mut active) = slot.lock() {
        if let Some(child) = active.as_mut() {
            let _ = child.kill();
        }
    }
}

fn terminate_child(slot: &Mutex<Option<Child>>) {
    if let Ok(mut active) = slot.lock() {
        if let Some(mut child) = active.take() {
            let _ = child.kill();
            let _ = child.wait();
        }
    }
}

fn set_error(shared: &Arc<Mutex<Shared>>, error: String) {
    if let Ok(mut s) = shared.lock() {
        s.error = Some(error);
    }
}

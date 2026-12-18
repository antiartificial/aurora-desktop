//! Motion for system chrome. One curve, ease-out: it starts at its maximum
//! velocity and decelerates, so a surface is already moving on the first frame
//! after the input that opened it. Ease-in (slow start) would make the same
//! click feel late; that is the stated preference this encodes.
//!
//! The curve is cubic ease-out, `1 - (1 - t)^3`. Its slope is 3 at t = 0 (three
//! times a linear ramp) and 0 at t = 1.

use std::time::{Duration, Instant};

/// Context menus: short, they sit under the pointer.
pub const MENU_MS: u64 = 140;
/// The settings panel is bigger and travels no further than a small scale-up,
/// so it gets a little longer.
pub const PANEL_MS: u64 = 180;

/// Where the animated surface starts, as a fraction of its final size.
pub const START_SCALE: f32 = 0.94;

/// A window opening. Longer than a menu because it is a bigger object arriving from further
/// away, and shorter than anything a person would call slow: past about 200 ms an opening window
/// stops reading as "arriving" and starts reading as "the machine is busy".
pub const WINDOW_MS: u64 = 170;

/// The one-time desktop reveal is longer than a window arrival, but still short
/// enough to finish before it reads as a loading screen.
pub const DESKTOP_REVEAL_MS: u64 = 420;
pub const DESKTOP_REVEAL_REDUCED_MS: u64 = 180;

/// A dock item arriving. Shorter than a window: it is small, close, and there may be several at
/// once when a session restores.
pub const DOCK_ITEM_MS: u64 = 150;

/// A window closing. Shorter than opening, and deliberately so: an arrival is worth watching and
/// a departure is in the way. Past about 150 ms, closing a window feels like waiting for it.
/// A dock item leaving. Shorter than its arrival for the same reason a window's close is
/// shorter than its open: you have already decided it should go, and a departure in the way is
/// the one animation that reads as lag.
pub const DOCK_ITEM_OUT_MS: u64 = 120;

pub const CLOSE_MS: u64 = 130;

/// How far a closing window shrinks before it is gone. It does not go to zero -- the last frames
/// of a shrink to nothing are a sub-pixel smear, and stopping while it is still a window reads
/// as it leaving rather than as it being crushed.
pub const CLOSE_END_SCALE: f32 = 0.90;

use crate::fx::theme::MotionMode;

/// `(alpha, scale)` for a window `elapsed_ms` into leaving, or `None` once it is gone.
pub fn window_departure(elapsed_ms: f32, mode: MotionMode) -> Option<(f32, f32)> {
    if mode == MotionMode::Off {
        return None;
    }
    if elapsed_ms >= CLOSE_MS as f32 {
        return None;
    }
    let t = ease_out_cubic(elapsed_ms / CLOSE_MS as f32);
    if mode == MotionMode::Reduced {
        return Some((1.0 - t, 1.0));
    }
    Some((1.0 - t, 1.0 - (1.0 - CLOSE_END_SCALE) * t))
}

/// Where an opening WINDOW starts. Nearer its final size than chrome does, because a window is
/// large: the same 0.94 on a 1200 px window is a 72 px leap, which reads as a lurch rather than
/// as an arrival.
pub const WINDOW_START_SCALE: f32 = 0.97;

pub fn ease_out_cubic(t: f32) -> f32 {
    let t = t.clamp(0.0, 1.0);
    1.0 - (1.0 - t).powi(3)
}

/// An appearance animation: `progress` runs 0 to 1 through the ease-out curve.
#[derive(Clone, Copy, Debug)]
pub struct Appear {
    start: Instant,
    dur: Duration,
}

impl Appear {
    pub fn new(ms: u64) -> Self {
        Appear { start: Instant::now(), dur: Duration::from_millis(ms) }
    }

    pub fn elapsed_ms(&self) -> f32 {
        self.start.elapsed().as_secs_f32() * 1000.0
    }

    pub fn duration_ms(&self) -> f32 {
        self.dur.as_secs_f32() * 1000.0
    }

    /// The first frame of an animation, for the log: how far in it was and how far along the curve.
    pub fn describe(&self) -> String {
        let (k, alpha) = self.frame();
        format!("first frame at {:.1} ms of {:.0}: linear would be {:.2}, ease-out is {:.2} (size {:.3})", self.elapsed_ms(), self.duration_ms(), (self.elapsed_ms() / self.duration_ms()).min(1.0), alpha, k)
    }

    pub fn eased(&self) -> f32 {
        ease_out_cubic(self.start.elapsed().as_secs_f32() / self.dur.as_secs_f32())
    }

    pub fn done(&self) -> bool {
        self.start.elapsed() >= self.dur
    }

    /// Size factor and opacity for the current frame. Exactly (1, 1) once done,
    /// so a settled surface is drawn exactly as its texture is.
    pub fn frame(&self) -> (f32, f32) {
        if self.done() {
            return (1.0, 1.0);
        }
        let e = self.eased();
        (START_SCALE + (1.0 - START_SCALE) * e, e)
    }
}

/// A value that eases to a new target on the same cubic ease-out, however often the target changes:
/// a change starts from wherever the value is NOW, so reversing mid-way never jumps. Used for the
/// window decorations' focus and hover (`shell/deco.rs`).
#[derive(Clone, Copy, Debug)]
pub struct Ease {
    from: f32,
    to: f32,
    start: Instant,
}

impl Ease {
    pub fn at(v: f32) -> Self {
        Ease { from: v, to: v, start: Instant::now() }
    }

    pub fn value(&self, ms: u64) -> f32 {
        if ms == 0 {
            return self.to;
        }
        let k = ease_out_cubic(self.start.elapsed().as_secs_f32() * 1000.0 / ms as f32);
        self.from + (self.to - self.from) * k
    }

    pub fn running(&self, ms: u64) -> bool {
        ms > 0 && self.from != self.to && self.start.elapsed().as_millis() < ms as u128
    }

    /// Head for `to`. Calling it every frame with the same target is a no-op.
    pub fn set(&mut self, to: f32, ms: u64) {
        if self.to != to {
            *self = Ease { from: self.value(ms), to, start: Instant::now() };
        }
    }
}

/// How far along a window's arrival is at `elapsed_ms`: `(alpha, scale)`, or `None` once it is
/// over. The policy lives here rather than in the Shell so it can be checked without building a
/// compositor, and so there is one place that decides what "arriving" looks like.
pub fn window_arrival(elapsed_ms: f32, mode: MotionMode) -> Option<(f32, f32)> {
    if mode == MotionMode::Off {
        return None;
    }
    if elapsed_ms >= WINDOW_MS as f32 {
        return None;
    }
    let t = ease_out_cubic(elapsed_ms / WINDOW_MS as f32);
    if mode == MotionMode::Reduced {
        return Some((t, 1.0));
    }
    Some((t, WINDOW_START_SCALE + (1.0 - WINDOW_START_SCALE) * t))
}

/// Startup background reveal progress and whether it uses the expanding aperture.
/// `None` means no motion state is needed (Off or complete).
pub fn desktop_arrival(elapsed_ms: f32, mode: MotionMode) -> Option<(f32, bool)> {
    let (duration, aperture) = match mode {
        MotionMode::Full => (DESKTOP_REVEAL_MS, true),
        MotionMode::Reduced => (DESKTOP_REVEAL_REDUCED_MS, false),
        MotionMode::Off => return None,
    };
    if elapsed_ms >= duration as f32 {
        return None;
    }
    Some((ease_out_cubic(elapsed_ms / duration as f32), aperture))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ease_out_is_fastest_at_the_start_and_settles_at_one() {
        assert_eq!(ease_out_cubic(0.0), 0.0);
        assert_eq!(ease_out_cubic(1.0), 1.0);
        // Ease-out is ahead of linear everywhere inside the interval.
        for i in 1..10 {
            let t = i as f32 / 10.0;
            assert!(ease_out_cubic(t) > t, "t={t}");
        }
        // Velocity only falls: each tenth of the time covers less distance than the one before.
        let steps: Vec<f32> = (0..10).map(|i| ease_out_cubic((i + 1) as f32 / 10.0) - ease_out_cubic(i as f32 / 10.0)).collect();
        assert!(steps.windows(2).all(|w| w[0] > w[1]), "{steps:?}");
        // Already 27% of the way after a tenth of the duration (linear would be 10%).
        assert!(ease_out_cubic(0.1) > 0.27);
    }

    #[test]
    fn a_finished_animation_is_exactly_full_size_and_opaque() {
        let a = Appear { start: Instant::now() - Duration::from_millis(500), dur: Duration::from_millis(MENU_MS) };
        assert_eq!(a.frame(), (1.0, 1.0));
        let b = Appear::new(10_000);
        let (k, alpha) = b.frame();
        assert!((START_SCALE..=1.0).contains(&k) && (0.0..=1.0).contains(&alpha));
    }

    #[test]
    fn an_ease_reverses_from_where_it_is_and_is_ahead_of_linear() {
        let mut e = Ease::at(0.0);
        e.set(1.0, 10_000);
        std::thread::sleep(Duration::from_millis(60));
        let v = e.value(10_000);
        assert!(v > 0.0 && v < 1.0);
        e.set(0.0, 10_000);
        assert!((e.value(10_000) - v).abs() < 0.05, "reversing starts from the current value, not from 1");
        assert_eq!(Ease::at(0.3).value(140), 0.3);
        let mut z = Ease::at(0.0);
        z.set(1.0, 0);
        assert_eq!(z.value(0), 1.0, "0 ms is instant");
    }
}

#[cfg(test)]
mod arrival_tests {
    use super::*;

    #[test]
    fn the_curve_starts_fast_and_ends_flat() {
        // Ease-OUT: already moving on the first frame after the input, and settling at the end.
        // Ease-in would make the same click feel late, which is the whole reason for the choice.
        assert!(ease_out_cubic(0.0) == 0.0);
        assert!((ease_out_cubic(1.0) - 1.0).abs() < 1e-6);
        // A third of the way through time, well past a third of the way through distance.
        assert!(ease_out_cubic(0.33) > 0.6, "{}", ease_out_cubic(0.33));
        // And the last third covers almost nothing, which is what "settling" means.
        assert!(ease_out_cubic(1.0) - ease_out_cubic(0.66) < 0.05);
    }

    #[test]
    fn the_curve_is_clamped_outside_its_domain() {
        // elapsed/duration can exceed 1 on a slow frame, and a window at 1.4 of its size would
        // be a very visible way to find that out.
        assert_eq!(ease_out_cubic(1.4), 1.0);
        assert_eq!(ease_out_cubic(-0.2), 0.0);
    }

    #[test]
    fn an_arrival_starts_small_and_faded_and_then_ends() {
        let (a0, s0) = window_arrival(0.0, MotionMode::Full).expect("just started");
        assert_eq!(a0, 0.0, "it starts invisible");
        assert_eq!(s0, WINDOW_START_SCALE, "and at its starting size");

        let (a1, s1) = window_arrival(WINDOW_MS as f32 * 0.5, MotionMode::Full).expect("half way through time");
        assert!(a1 > 0.5 && s1 > s0, "ease-out is past half way by half time: {a1}");

        // Over, and over for good: the entry has to retire or the compositor transforms that
        // window forever, for every window ever opened, with nothing on screen looking wrong.
        assert!(window_arrival(WINDOW_MS as f32, MotionMode::Full).is_none(), "done exactly at the end");
        assert!(window_arrival(WINDOW_MS as f32 * 4.0, MotionMode::Full).is_none(), "and stays done");
    }

    #[test]
    fn reduced_motion_keeps_window_fades_without_scaling() {
        let (arrival_alpha, arrival_scale) = window_arrival(0.0, MotionMode::Reduced).unwrap();
        assert_eq!(arrival_alpha, 0.0);
        assert_eq!(arrival_scale, 1.0);
        let (departure_alpha, departure_scale) = window_departure(0.0, MotionMode::Reduced).unwrap();
        assert_eq!(departure_alpha, 1.0);
        assert_eq!(departure_scale, 1.0);
    }

    #[test]
    fn motion_off_completes_window_transitions_immediately() {
        assert!(window_arrival(0.0, MotionMode::Off).is_none());
        assert!(window_departure(0.0, MotionMode::Off).is_none());
    }

    #[test]
    fn desktop_arrival_is_a_brief_aperture_or_reduced_fade_and_off_has_no_state() {
        assert_eq!(desktop_arrival(0.0, MotionMode::Full), Some((0.0, true)));
        let (p, aperture) = desktop_arrival(DESKTOP_REVEAL_MS as f32 * 0.5, MotionMode::Full).unwrap();
        assert!(p > 0.5 && aperture);
        assert_eq!(desktop_arrival(DESKTOP_REVEAL_MS as f32, MotionMode::Full), None);

        assert_eq!(desktop_arrival(0.0, MotionMode::Reduced), Some((0.0, false)));
        assert_eq!(desktop_arrival(DESKTOP_REVEAL_REDUCED_MS as f32, MotionMode::Reduced), None);
        assert_eq!(desktop_arrival(0.0, MotionMode::Off), None);
    }

    #[test]
    fn a_departure_fades_out_and_is_quicker_than_an_arrival() {
        let (a0, s0) = window_departure(0.0, MotionMode::Full).expect("just started");
        assert_eq!(a0, 1.0, "it starts fully visible: it was on screen a moment ago");
        assert_eq!(s0, 1.0, "and at its real size");

        let (a1, s1) = window_departure(CLOSE_MS as f32 * 0.5, MotionMode::Full).expect("mid-flight");
        assert!(a1 < 0.5 && s1 < 1.0, "fading and shrinking: {a1} {s1}");
        assert!(s1 > CLOSE_END_SCALE, "and not past where it stops");

        assert!(window_departure(CLOSE_MS as f32, MotionMode::Full).is_none());
        // An arrival is worth watching; a departure is in the way.
        assert!(CLOSE_MS < WINDOW_MS);
    }

    #[test]
    fn a_dock_item_arrives_faster_than_a_window() {
        // It is small, close, and several may arrive at once when a session restores. A window's
        // timing on a dock pill would read as the dock being slow to agree that an app started.
        assert!(DOCK_ITEM_MS < WINDOW_MS);
        assert!(DOCK_ITEM_MS >= MENU_MS, "and not so fast it is a flicker");
    }

    #[test]
    fn a_window_starts_nearer_its_size_than_chrome_does() {
        // 0.94 of a 1200 px window is a 72 px leap, which reads as a lurch rather than as an
        // arrival. Chrome is small and can afford the bigger move.
        assert!(WINDOW_START_SCALE > START_SCALE);
        assert!(WINDOW_START_SCALE < 1.0);
    }
}

#[cfg(test)]
mod dock_departure_tests {
    use super::*;

    #[test]
    fn a_dock_item_leaves_faster_than_it_arrives() {
        // The same reason a window's close is quicker than its open: you have already decided
        // it should go, so anything in the way reads as lag rather than as motion.
        assert!(DOCK_ITEM_OUT_MS < DOCK_ITEM_MS);
        // And not so fast that it is a blink, which is the thing it replaces.
        assert!(DOCK_ITEM_OUT_MS >= 90, "{DOCK_ITEM_OUT_MS}ms is a flicker, not a departure");
    }

    #[test]
    fn the_departure_curve_runs_the_whole_way_and_stops() {
        // Width is scaled by 1 - t, so t must reach ~1 or the item is left as a visible sliver.
        let at = |frac: f32| ease_out_cubic(frac);
        assert!(at(0.0) <= 0.01, "starts full width");
        assert!(at(1.0) >= 0.99, "ends at nothing: {}", at(1.0));
        // Monotone, so it never grows back part-way through.
        let mut last = -1.0;
        for i in 0..=20 {
            let v = at(i as f32 / 20.0);
            assert!(v >= last, "curve went backwards at {i}");
            last = v;
        }
    }
}

//! Coordinated multi-surface transition groups (docs/future-directions.md §3.7).
//!
//! One clock, one curve or spring, several surfaces, interruptible and retargetable
//! as a single unit. Replaces independent per-surface `Ease` clocks for transitions
//! that move several surfaces together (for example, a window closing while its
//! Deskbar row and dock neighbours shift).
//!
//! Strictly obeys `MotionMode` (`Full`, `Reduced`, `Off`) and `--freeze-time`:
//! - `MotionMode::Off` completes immediately with exact target values.
//! - `MotionMode::Reduced` preserves opacity fades, drops geometric scale/offset
//!   motion, removes spring bounce, and collapses staging delays.
//! - `freeze_time = true` settles immediately to deterministic target values so
//!   frozen frames are byte-identical regardless of wall clock.

#![allow(dead_code)]

use crate::{
    fx::theme::MotionMode,
    shell::motion::{CLOSE_END_SCALE, CLOSE_MS, DOCK_ITEM_OUT_MS, WINDOW_MS, WINDOW_START_SCALE, ease_out_cubic},
};

/// Shared curve for a transition group.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Curve {
    /// Cubic ease-out, `1 - (1 - t)^3`, matching `shell::motion::ease_out_cubic`.
    EaseOutCubic,
    /// Analytic spring parameterized by `(duration_ms, bounce)` (visual-system.md §5.2).
    /// `bounce == 0.0` is critically damped; `bounce` in `(0.0, 0.5]` is underdamped.
    Spring { bounce: f32 },
}

impl Curve {
    /// Evaluate normalized progress `t` in `[0.0, 1.0]`.
    pub fn evaluate(self, t: f32, mode: MotionMode) -> f32 {
        let t = t.clamp(0.0, 1.0);
        if t <= 0.0 {
            return 0.0;
        }
        if t >= 1.0 {
            return 1.0;
        }
        match self {
            Curve::EaseOutCubic => ease_out_cubic(t),
            Curve::Spring { bounce } => {
                let b = if mode == MotionMode::Reduced { 0.0 } else { bounce.clamp(0.0, 0.5) };
                spring_eval(t, b)
            }
        }
    }
}

/// Analytic unit-step response of a spring with perceptual duration = 1 and bounce in [0, 0.5].
/// Normalized so f(0) = 0 and f(1) = 1 cleanly without a terminal pop.
fn spring_eval(t: f32, bounce: f32) -> f32 {
    let zeta = (1.0 - bounce).clamp(0.5, 1.0);
    // Natural frequency chosen so a critically damped spring reaches >99.5% by t = 1.
    let omega = 2.0 * std::f32::consts::PI;
    let raw = |u: f32| -> f32 {
        if zeta >= 0.999 {
            let e = (-omega * u).exp();
            1.0 - e * (1.0 + omega * u)
        } else {
            let wd = omega * (1.0 - zeta * zeta).sqrt();
            let e = (-zeta * omega * u).exp();
            1.0 - e * ((wd * u).cos() + (zeta * omega / wd) * (wd * u).sin())
        }
    };
    let end = raw(1.0);
    if end.abs() < 1e-6 {
        return t;
    }
    raw(t) / end
}

/// Target pose for one member of a transition group.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct MemberTarget {
    pub alpha: f32,
    pub scale: f32,
    pub offset: (f32, f32),
    pub delay_ms: f32,
}

/// Declarative specification of one participating surface or chrome element.
#[derive(Clone, Debug, PartialEq)]
pub struct MemberSpec {
    pub id: String,
    pub from_alpha: f32,
    pub to_alpha: f32,
    pub from_scale: f32,
    pub to_scale: f32,
    pub from_offset: (f32, f32),
    pub to_offset: (f32, f32),
    /// Stagger delay from the group's shared start clock, in milliseconds.
    pub delay_ms: f32,
    /// Optional override for this member's active window; defaults to `group.duration_ms - delay_ms`.
    pub duration_ms: Option<f32>,
}

impl MemberSpec {
    pub fn new(id: impl Into<String>) -> Self {
        Self {
            id: id.into(),
            from_alpha: 1.0,
            to_alpha: 1.0,
            from_scale: 1.0,
            to_scale: 1.0,
            from_offset: (0.0, 0.0),
            to_offset: (0.0, 0.0),
            delay_ms: 0.0,
            duration_ms: None,
        }
    }

    pub fn alpha(mut self, from: f32, to: f32) -> Self {
        self.from_alpha = from;
        self.to_alpha = to;
        self
    }

    pub fn scale(mut self, from: f32, to: f32) -> Self {
        self.from_scale = from;
        self.to_scale = to;
        self
    }

    pub fn offset(mut self, from: (f32, f32), to: (f32, f32)) -> Self {
        self.from_offset = from;
        self.to_offset = to;
        self
    }

    pub fn delay_ms(mut self, ms: f32) -> Self {
        self.delay_ms = ms.max(0.0);
        self
    }

    pub fn duration_ms(mut self, ms: f32) -> Self {
        self.duration_ms = Some(ms.max(0.0));
        self
    }
}

/// Sampled state of one member at a given instant.
#[derive(Clone, Debug, PartialEq)]
pub struct MemberSample {
    pub id: String,
    pub progress: f32,
    pub alpha: f32,
    pub scale: f32,
    pub offset: (f32, f32),
    pub done: bool,
}

/// Lifecycle state of a `TransitionGroup`.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum GroupState {
    Idle,
    Running { started_ms: f64 },
    Completed,
    Cancelled,
}

/// A named, interruptible multi-surface transition driven by one shared clock.
#[derive(Clone, Debug)]
pub struct TransitionGroup {
    pub name: String,
    pub duration_ms: f32,
    pub curve: Curve,
    pub members: Vec<MemberSpec>,
    state: GroupState,
    freeze_time: bool,
}

impl TransitionGroup {
    pub fn new(name: impl Into<String>, duration_ms: f32, curve: Curve, members: Vec<MemberSpec>) -> Self {
        Self {
            name: name.into(),
            duration_ms: duration_ms.max(0.0),
            curve,
            members,
            state: GroupState::Idle,
            freeze_time: false,
        }
    }

    pub fn with_freeze_time(mut self, freeze: bool) -> Self {
        self.freeze_time = freeze;
        self
    }

    pub fn state(&self) -> GroupState {
        self.state
    }

    pub fn is_active(&self) -> bool {
        matches!(self.state, GroupState::Running { .. })
    }

    /// Total span across all members, taking per-member delays and durations into account.
    pub fn total_span_ms(&self, mode: MotionMode) -> f32 {
        if mode == MotionMode::Off || self.freeze_time {
            return 0.0;
        }
        let mut span = self.duration_ms;
        for m in &self.members {
            let delay = if mode == MotionMode::Reduced { 0.0 } else { m.delay_ms.max(0.0) };
            let dur = m.duration_ms.unwrap_or_else(|| (self.duration_ms - delay).max(0.0));
            span = span.max(delay + dur);
        }
        span
    }

    /// Start the group on the shared clock at `now_ms`.
    pub fn start(&mut self, now_ms: f64, mode: MotionMode) {
        if mode == MotionMode::Off || self.freeze_time || self.total_span_ms(mode) <= 0.0 {
            self.state = GroupState::Completed;
            return;
        }
        self.state = GroupState::Running { started_ms: now_ms };
    }

    /// Sample every member at `now_ms`. Automatically transitions `Running` -> `Completed`
    /// once all members reach their final target.
    pub fn sample(&mut self, now_ms: f64, mode: MotionMode) -> Vec<MemberSample> {
        if self.freeze_time || mode == MotionMode::Off {
            if matches!(self.state, GroupState::Running { .. }) {
                self.state = GroupState::Completed;
            }
            return self.settled_samples();
        }
        let started_ms = match self.state {
            GroupState::Idle => {
                return self
                    .members
                    .iter()
                    .map(|m| MemberSample {
                        id: m.id.clone(),
                        progress: 0.0,
                        alpha: m.from_alpha,
                        scale: if mode == MotionMode::Reduced { m.to_scale } else { m.from_scale },
                        offset: if mode == MotionMode::Reduced { m.to_offset } else { m.from_offset },
                        done: false,
                    })
                    .collect();
            }
            GroupState::Completed | GroupState::Cancelled => return self.settled_samples(),
            GroupState::Running { started_ms } => started_ms,
        };

        let elapsed = (now_ms - started_ms).max(0.0) as f32;
        let mut all_done = true;
        let mut out = Vec::with_capacity(self.members.len());
        for m in &self.members {
            let delay = if mode == MotionMode::Reduced { 0.0 } else { m.delay_ms.max(0.0) };
            let dur = m.duration_ms.unwrap_or_else(|| (self.duration_ms - delay).max(0.0));
            let (raw_t, done) = if dur <= 0.0 {
                (if elapsed >= delay { 1.0 } else { 0.0 }, elapsed >= delay)
            } else if elapsed <= delay {
                (0.0, false)
            } else if elapsed >= delay + dur {
                (1.0, true)
            } else {
                ((elapsed - delay) / dur, false)
            };
            if !done {
                all_done = false;
            }
            let p = if done { 1.0 } else { self.curve.evaluate(raw_t, mode) };
            let alpha = lerp(m.from_alpha, m.to_alpha, p).clamp(0.0, 1.0);
            let (scale, offset) = if mode == MotionMode::Reduced {
                (m.to_scale, m.to_offset)
            } else {
                (
                    lerp(m.from_scale, m.to_scale, p),
                    (
                        lerp(m.from_offset.0, m.to_offset.0, p),
                        lerp(m.from_offset.1, m.to_offset.1, p),
                    ),
                )
            };
            out.push(MemberSample {
                id: m.id.clone(),
                progress: p,
                alpha,
                scale,
                offset,
                done,
            });
        }
        if all_done {
            self.state = GroupState::Completed;
        }
        out
    }

    /// Interrupt the group at `now_ms`, pinning every member at its current live pose
    /// and marking the group `Cancelled`. Returns the exact hand-off snapshot.
    pub fn interrupt(&mut self, now_ms: f64, mode: MotionMode) -> Vec<MemberSample> {
        let snap = self.sample(now_ms, mode);
        for (m, s) in self.members.iter_mut().zip(snap.iter()) {
            m.from_alpha = s.alpha;
            m.to_alpha = s.alpha;
            m.from_scale = s.scale;
            m.to_scale = s.scale;
            m.from_offset = s.offset;
            m.to_offset = s.offset;
        }
        self.state = GroupState::Cancelled;
        snap
    }

    /// Retarget the group in flight at `now_ms` without any visual jump: every member
    /// starts from its current sampled value and heads smoothly to its new target on
    /// one shared clock.
    pub fn retarget(
        &mut self,
        now_ms: f64,
        mode: MotionMode,
        new_targets: &[(String, MemberTarget)],
        new_duration_ms: Option<f32>,
    ) {
        let snap = self.sample(now_ms, mode);
        for (m, s) in self.members.iter_mut().zip(snap.iter()) {
            m.from_alpha = s.alpha;
            m.from_scale = s.scale;
            m.from_offset = s.offset;
            m.delay_ms = 0.0;
            m.duration_ms = None;
            if let Some((_, target)) = new_targets.iter().find(|(id, _)| id == &m.id) {
                m.to_alpha = target.alpha;
                m.to_scale = target.scale;
                m.to_offset = target.offset;
                m.delay_ms = target.delay_ms.max(0.0);
            }
        }
        if let Some(d) = new_duration_ms {
            self.duration_ms = d.max(0.0);
        }
        self.start(now_ms, mode);
    }

    /// Reverse every member back toward its original starting pose from its current live pose.
    pub fn reverse(&mut self, now_ms: f64, mode: MotionMode) {
        let targets: Vec<(String, MemberTarget)> = self
            .members
            .iter()
            .map(|m| {
                (
                    m.id.clone(),
                    MemberTarget {
                        alpha: m.from_alpha,
                        scale: m.from_scale,
                        offset: m.from_offset,
                        delay_ms: 0.0,
                    },
                )
            })
            .collect();
        self.retarget(now_ms, mode, &targets, None);
    }

    /// Cancel the group immediately without advancing further.
    pub fn cancel(&mut self) {
        self.state = GroupState::Cancelled;
    }

    fn settled_samples(&self) -> Vec<MemberSample> {
        self.members
            .iter()
            .map(|m| MemberSample {
                id: m.id.clone(),
                progress: 1.0,
                alpha: m.to_alpha,
                scale: m.to_scale,
                offset: m.to_offset,
                done: true,
            })
            .collect()
    }
}

fn lerp(a: f32, b: f32, t: f32) -> f32 {
    a + (b - a) * t
}

/// Named preset: a window closing while its dock item collapses and its Deskbar row fades.
pub fn window_close_group(window_id: &str, dock_id: &str, deskbar_id: &str) -> TransitionGroup {
    TransitionGroup::new(
        "window_close",
        CLOSE_MS as f32,
        Curve::EaseOutCubic,
        vec![
            MemberSpec::new(window_id)
                .alpha(1.0, 0.0)
                .scale(1.0, CLOSE_END_SCALE),
            MemberSpec::new(dock_id)
                .alpha(1.0, 0.0)
                .scale(1.0, 0.85)
                .duration_ms(DOCK_ITEM_OUT_MS as f32),
            MemberSpec::new(deskbar_id)
                .alpha(1.0, 0.0)
                .delay_ms(20.0),
        ],
    )
}

/// Named preset: a window arriving together with its dock pill.
pub fn window_open_group(window_id: &str, dock_id: &str) -> TransitionGroup {
    TransitionGroup::new(
        "window_open",
        WINDOW_MS as f32,
        Curve::Spring { bounce: 0.15 },
        vec![
            MemberSpec::new(window_id)
                .alpha(0.0, 1.0)
                .scale(WINDOW_START_SCALE, 1.0),
            MemberSpec::new(dock_id)
                .alpha(0.0, 1.0)
                .scale(0.92, 1.0)
                .delay_ms(15.0),
        ],
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn coordinated_group_drives_multiple_surfaces_on_one_clock_and_completes() {
        let mut g = window_close_group("win:1", "dock:1", "deskbar:1");
        assert_eq!(g.state(), GroupState::Idle);
        g.start(1000.0, MotionMode::Full);
        assert!(g.is_active());

        let s0 = g.sample(1000.0, MotionMode::Full);
        assert_eq!(s0.len(), 3);
        assert_eq!(s0[0].alpha, 1.0);
        assert_eq!(s0[0].scale, 1.0);
        assert_eq!(s0[2].alpha, 1.0, "delayed deskbar member starts at t=0");

        let s_mid = g.sample(1065.0, MotionMode::Full);
        assert!(s_mid[0].alpha < 0.5 && s_mid[0].scale < 1.0 && s_mid[0].scale > CLOSE_END_SCALE);
        assert!(s_mid[1].alpha < s_mid[0].alpha, "shorter dock departure leads window close");
        assert!(s_mid[2].alpha > s_mid[0].alpha, "staggered deskbar row lags behind window close");
        assert!(g.is_active());

        let s_end = g.sample(1000.0 + CLOSE_MS as f64 + 25.0, MotionMode::Full);
        assert_eq!(g.state(), GroupState::Completed);
        assert!(!g.is_active());
        for m in &s_end {
            assert!(m.done);
            assert_eq!(m.alpha, 0.0);
        }
        assert_eq!(s_end[0].scale, CLOSE_END_SCALE);
    }

    #[test]
    fn mid_flight_retarget_and_reverse_preserve_current_values_without_jumping() {
        let mut g = TransitionGroup::new(
            "drawer",
            200.0,
            Curve::EaseOutCubic,
            vec![
                MemberSpec::new("panel").alpha(0.0, 1.0).offset((0.0, 40.0), (0.0, 0.0)),
                MemberSpec::new("scrim").alpha(0.0, 0.6),
            ],
        );
        g.start(0.0, MotionMode::Full);
        let mid = g.sample(80.0, MotionMode::Full);
        assert!(mid[0].alpha > 0.5 && mid[0].offset.1 < 20.0);

        // Reverse in-flight: at the exact instant of reversal, every member stays at its live value.
        g.reverse(80.0, MotionMode::Full);
        assert!(g.is_active());
        let at_rev = g.sample(80.0, MotionMode::Full);
        assert!((at_rev[0].alpha - mid[0].alpha).abs() < 1e-5);
        assert!((at_rev[0].offset.1 - mid[0].offset.1).abs() < 1e-4);
        assert!((at_rev[1].alpha - mid[1].alpha).abs() < 1e-5);

        // After the full duration, it settles cleanly back at the original start.
        let settled = g.sample(280.0, MotionMode::Full);
        assert_eq!(g.state(), GroupState::Completed);
        assert_eq!(settled[0].alpha, 0.0);
        assert_eq!(settled[0].offset, (0.0, 40.0));
        assert_eq!(settled[1].alpha, 0.0);
    }

    #[test]
    fn interrupt_pins_live_pose_and_cancel_stops_the_group() {
        let mut g = window_open_group("win:2", "dock:2");
        g.start(500.0, MotionMode::Full);
        let snap = g.interrupt(560.0, MotionMode::Full);
        assert_eq!(g.state(), GroupState::Cancelled);
        assert!(!g.is_active());
        assert!(snap[0].alpha > 0.0 && snap[0].alpha < 1.0);
        // Subsequent sampling stays pinned at the interrupted pose.
        let later = g.sample(900.0, MotionMode::Full);
        assert_eq!(later[0].alpha, snap[0].alpha);
        assert_eq!(later[0].scale, snap[0].scale);

        let mut g2 = window_open_group("win:3", "dock:3");
        g2.start(100.0, MotionMode::Full);
        g2.cancel();
        assert_eq!(g2.state(), GroupState::Cancelled);
        assert!(!g2.is_active());
    }

    #[test]
    fn reduced_motion_keeps_opacity_fades_and_suppresses_scale_offset_and_stagger() {
        let mut g = TransitionGroup::new(
            "minimize",
            160.0,
            Curve::Spring { bounce: 0.35 },
            vec![
                MemberSpec::new("win")
                    .alpha(1.0, 0.0)
                    .scale(1.0, 0.4)
                    .offset((0.0, 0.0), (120.0, 400.0)),
                MemberSpec::new("dock")
                    .alpha(0.0, 1.0)
                    .scale(0.8, 1.0)
                    .delay_ms(40.0),
            ],
        );
        g.start(0.0, MotionMode::Reduced);
        assert!(g.is_active());
        let s = g.sample(40.0, MotionMode::Reduced);
        // Opacity animates smoothly for both (no stagger delay in Reduced).
        assert!(s[0].alpha > 0.0 && s[0].alpha < 1.0);
        assert!(s[1].alpha > 0.0 && s[1].alpha < 1.0, "stagger delay collapsed in Reduced mode");
        // Scale and offset sit at their final values without geometric motion.
        assert_eq!(s[0].scale, 0.4);
        assert_eq!(s[0].offset, (120.0, 400.0));
        assert_eq!(s[1].scale, 1.0);
        // No overshoot in Reduced mode.
        for step in 0..=20 {
            let sample = g.sample(step as f64 * 8.0, MotionMode::Reduced);
            assert!(sample[0].progress <= 1.0001 && sample[0].progress >= 0.0);
        }
    }

    #[test]
    fn motion_off_and_freeze_time_complete_immediately_and_deterministically() {
        let mut off = window_close_group("win:off", "dock:off", "desk:off");
        off.start(100.0, MotionMode::Off);
        assert_eq!(off.state(), GroupState::Completed);
        assert!(!off.is_active());
        let s_off = off.sample(100.0, MotionMode::Off);
        assert!(s_off.iter().all(|m| m.done && m.alpha == 0.0));

        let mut frozen = window_open_group("win:frz", "dock:frz").with_freeze_time(true);
        frozen.start(100.0, MotionMode::Full);
        assert_eq!(frozen.state(), GroupState::Completed);
        let a = frozen.sample(100.0, MotionMode::Full);
        let b = frozen.sample(99_999.0, MotionMode::Full);
        assert_eq!(a, b, "frozen transition is byte-identical across arbitrary timestamps");
        assert!(a.iter().all(|m| m.done && m.alpha == 1.0 && m.scale == 1.0));
    }

    #[test]
    fn spring_with_bounce_overshoots_slightly_and_settles_at_one() {
        let mut g = TransitionGroup::new(
            "spring",
            200.0,
            Curve::Spring { bounce: 0.35 },
            vec![MemberSpec::new("card").scale(0.8, 1.0)],
        );
        g.start(0.0, MotionMode::Full);
        let mut max_p = 0.0f32;
        for ms in 1..200 {
            let s = g.sample(ms as f64, MotionMode::Full);
            max_p = max_p.max(s[0].progress);
        }
        assert!(max_p > 1.0, "underdamped spring should overshoot 1.0 slightly (got {max_p})");
        let end = g.sample(200.0, MotionMode::Full);
        assert_eq!(end[0].progress, 1.0);
        assert_eq!(end[0].scale, 1.0);
        assert_eq!(g.state(), GroupState::Completed);
    }
}

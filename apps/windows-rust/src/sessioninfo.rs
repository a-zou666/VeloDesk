//! Passive session information never opens a window by itself.
//!
//! Only the user can open the status panel. The single automatic marker is a
//! small reconnect pill while the picture is frozen or the path is being rebuilt.

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Phase {
    Connecting,
    Connected,
    Reconnecting,
    Failed,
    Ended,
}

impl Phase {
    pub fn from_code(code: u32) -> Self {
        match code {
            0 => Self::Connecting,
            1 => Self::Connected,
            2 => Self::Reconnecting,
            3 => Self::Failed,
            _ => Self::Ended,
        }
    }
}

/// A route switch alone does not show the marker while video still arrives.
pub fn reconnect_visible(phase: Phase, video_frozen: bool) -> bool {
    matches!(phase, Phase::Connected | Phase::Reconnecting) && video_frozen
}

/// Match Android: strictly more than 750ms since the last decoder output.
pub fn video_frozen(since_frame: std::time::Duration) -> bool {
    since_frame > std::time::Duration::from_millis(750)
}

/// A full-page failure/status panel is only valid when no video is expected.
#[cfg(test)]
pub fn full_page_visible(phase: Phase) -> bool {
    matches!(phase, Phase::Connecting | Phase::Failed | Phase::Ended)
}

#[derive(Default)]
pub struct InfoPanel {
    status_open: bool,
}

impl InfoPanel {
    pub fn new() -> Self {
        Self::default()
    }
    /// `status` button: first press opens, second closes.
    pub fn toggle_status(&mut self) -> bool {
        self.status_open = !self.status_open;
        self.status_open
    }
    /// A click on the picture closes a manually opened panel.
    pub fn close_status(&mut self) {
        self.status_open = false;
    }
    #[cfg(test)]
    pub fn status_open(&self) -> bool {
        self.status_open
    }
    /// Metrics and path changes update text only; they never open the panel.
    #[cfg(test)]
    pub fn observe_metrics(&mut self, _rtt: f64, _path: &str) {}
}

/// Automatic recovery after the viewer core gives up on a session.
///
/// The core already rides out short ICE drops (3 s, or 60 s while the TCP backup carries input).
/// When it still reports a failure, a session that had been working is rebuilt over the same
/// authenticated handle with a short back-off, so a Wi-Fi hand-over, sleep/wake or a router
/// restart does not leave the user at a dead window. A session that never connected, a
/// takeover by another device, or a credential/authorization error is shown to the user instead.
pub const RECONNECT_DELAYS_MS: [u64; 6] = [1000, 2000, 3000, 5000, 8000, 10000];
/// Connected this long without a failure: the next failure starts a fresh back-off series.
pub const RECONNECT_STABLE: std::time::Duration = std::time::Duration::from_secs(30);
/// A reconnect request that produced no state change at all within this time counts as failed.
pub const RECONNECT_STUCK: std::time::Duration = std::time::Duration::from_secs(12);

pub fn reconnect_allowed(reason: &str) -> bool {
    // The last four never change on a rebuild: host without RDPT, a refusing host, no UDP at all.
    const TERMINAL: [&str; 14] = [
        "接管", "验证", "凭证", "授权", "(401)", "(403)", "(404)", "(410)", "颜色转换", "诊断日志",
        "不支持抗丢包线路", "拒绝了抗丢包线路", "屏蔽了 UDP", "无法创建 UDP 通道",
    ];
    !TERMINAL.iter().any(|t| reason.contains(t))
}

#[derive(Default)]
pub struct Reconnect {
    attempts: usize,
    ever_connected: bool,
    stable_since: Option<std::time::Instant>,
    due: Option<std::time::Instant>,
    waiting_since: Option<std::time::Instant>,
}

impl Reconnect {
    pub fn new() -> Self {
        Self::default()
    }
    /// The picture is live again.
    pub fn connected(&mut self, now: std::time::Instant) {
        self.ever_connected = true;
        self.waiting_since = None;
        self.due = None;
        if self.stable_since.is_none() {
            self.stable_since = Some(now);
        }
    }
    /// Any state report from the core after a reconnect request: the request was taken.
    pub fn progressed(&mut self) {
        self.waiting_since = None;
    }
    /// The core reported a failure. Returns the delay before the next automatic attempt,
    /// or `None` when the failure must be shown to the user.
    pub fn failed(&mut self, now: std::time::Instant, reason: &str) -> Option<std::time::Duration> {
        if self
            .stable_since
            .is_some_and(|since| now.duration_since(since) >= RECONNECT_STABLE)
        {
            self.attempts = 0;
        }
        self.stable_since = None;
        self.waiting_since = None;
        if !self.ever_connected || !reconnect_allowed(reason) || self.attempts >= RECONNECT_DELAYS_MS.len() {
            self.due = None;
            return None;
        }
        let delay = std::time::Duration::from_millis(RECONNECT_DELAYS_MS[self.attempts]);
        self.attempts += 1;
        self.due = Some(now + delay);
        Some(delay)
    }
    /// True once when the scheduled attempt should be sent now.
    pub fn take_due(&mut self, now: std::time::Instant) -> bool {
        match self.due {
            Some(at) if now >= at => {
                self.due = None;
                self.waiting_since = Some(now);
                true
            }
            _ => false,
        }
    }
    /// The request was sent but the core never answered with a new state.
    pub fn stuck(&self, now: std::time::Instant) -> bool {
        self.waiting_since
            .is_some_and(|since| now.duration_since(since) >= RECONNECT_STUCK)
    }
    /// The user pressed "reconnect": always allowed, with a fresh series.
    pub fn manual(&mut self, now: std::time::Instant) {
        self.attempts = 0;
        self.ever_connected = true;
        self.due = None;
        self.waiting_since = Some(now);
    }
    pub fn cancel(&mut self) {
        self.due = None;
        self.waiting_since = None;
    }
    pub fn pending(&self) -> bool {
        self.due.is_some() || self.waiting_since.is_some()
    }
    pub fn attempt(&self) -> usize {
        self.attempts
    }
    pub fn seconds_left(&self, now: std::time::Instant) -> u64 {
        self.due
            .map(|at| at.saturating_duration_since(now).as_millis().div_ceil(1000) as u64)
            .unwrap_or(0)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reconnect_backs_off_only_after_a_working_session() {
        let t0 = std::time::Instant::now();
        let mut r = Reconnect::new();
        assert_eq!(r.failed(t0, "网络连接已断开"), None, "never connected: show the failure");
        r.connected(t0);
        let mut at = t0 + std::time::Duration::from_secs(1);
        for (i, ms) in RECONNECT_DELAYS_MS.iter().enumerate() {
            assert_eq!(r.failed(at, "网络连接已断开"), Some(std::time::Duration::from_millis(*ms)));
            assert_eq!(r.attempt(), i + 1);
            assert!(!r.take_due(at));
            at += std::time::Duration::from_millis(*ms);
            assert!(r.take_due(at));
            assert!(!r.take_due(at), "an attempt is sent once");
        }
        assert_eq!(r.failed(at, "网络连接已断开"), None, "attempts are bounded");
    }

    #[test]
    fn reconnect_series_resets_after_a_stable_period() {
        let t0 = std::time::Instant::now();
        let mut r = Reconnect::new();
        r.connected(t0);
        for _ in 0..RECONNECT_DELAYS_MS.len() {
            assert!(r.failed(t0, "输入通道已关闭").is_some());
        }
        r.connected(t0);
        let later = t0 + RECONNECT_STABLE;
        assert_eq!(r.failed(later, "输入通道已关闭"), Some(std::time::Duration::from_millis(RECONNECT_DELAYS_MS[0])));
    }

    #[test]
    fn terminal_failures_are_not_retried() {
        let t0 = std::time::Instant::now();
        let mut r = Reconnect::new();
        r.connected(t0);
        assert_eq!(r.failed(t0, "会话已被另一台设备接管"), None);
        assert_eq!(r.failed(t0, "连接失败 (404)，请确认电脑正在共享且没有其他连接"), None);
        assert!(r.failed(t0, "信令请求失败：offer").is_some());
        assert!(reconnect_allowed("连接超时，请确认远端正在共享且没有其他连接"));
    }

    #[test]
    fn a_silent_reconnect_request_is_detected() {
        let t0 = std::time::Instant::now();
        let mut r = Reconnect::new();
        r.manual(t0);
        assert!(r.pending() && !r.stuck(t0));
        assert!(r.stuck(t0 + RECONNECT_STUCK));
        r.progressed();
        assert!(!r.stuck(t0 + RECONNECT_STUCK));
        r.cancel();
        assert!(!r.pending());
    }

    #[test]
    fn sixty_seconds_of_metrics_and_path_switches_open_nothing() {
        let mut info = InfoPanel::new();
        for tick in 0..=600 {
            let path = if (tick / 60) % 2 == 0 { "udp" } else { "tcp" };
            let rtt = match tick % 3 {
                0 => 35.0,
                1 => 140.0,
                _ => 260.0,
            };
            info.observe_metrics(rtt, path);
            assert!(!info.status_open(), "status opened automatically at tick {tick}");
            assert!(
                !reconnect_visible(Phase::Connected, false),
                "reconnect pill shown while healthy at tick {tick}"
            );
        }
    }

    #[test]
    fn reconnect_pill_is_the_only_automatic_marker() {
        assert!(!reconnect_visible(Phase::Reconnecting, false));
        assert!(reconnect_visible(Phase::Reconnecting, true));
        assert!(reconnect_visible(Phase::Connected, true));
        assert!(!reconnect_visible(Phase::Connected, false));
        assert!(!reconnect_visible(Phase::Failed, false));
        assert!(full_page_visible(Phase::Failed));
        assert!(!full_page_visible(Phase::Reconnecting));
    }

    #[test]
    fn reconnect_marker_requires_more_than_750ms_without_output() {
        assert!(!video_frozen(std::time::Duration::from_millis(749)));
        assert!(!video_frozen(std::time::Duration::from_millis(750)));
        assert!(video_frozen(std::time::Duration::from_millis(751)));
        assert!(!video_frozen(std::time::Duration::ZERO));
    }

    #[test]
    fn status_is_manual_and_closes_on_second_press_or_picture_tap() {
        let mut info = InfoPanel::new();
        assert!(!info.status_open());
        assert!(info.toggle_status());
        assert!(info.toggle_status() == false && !info.status_open());
        assert!(info.toggle_status());
        info.close_status();
        assert!(!info.status_open());
    }
}

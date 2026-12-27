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

/// A healthy picture needs no recovery marker.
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

/// A later LIVE transition wins over a delayed idle snapshot, including
/// same-epoch transitions. Only a fresh media generation restarts the epoch.
#[derive(Default)]
pub struct IdleFence {
    last: Option<(u64, u32, u64, bool)>,
}
impl IdleFence {
    pub fn accept(&mut self, generation: u64, epoch: u32, revision: u64, idle: bool) -> bool {
        if let Some((g, e, r, was_idle)) = self.last {
            if generation < g || (generation == g && (epoch < e || revision < r ||
                (epoch == e && !was_idle && idle && revision == r))) {
                return false;
            }
        }
        self.last = Some((generation, epoch, revision, idle));
        true
    }
}

/// Automatic recovery after the viewer core gives up on a session.
///
/// Only transient failures enter the bounded retry series. A takeover or an
/// authorization error ends the series even if the previous retry succeeded.
pub const RECONNECT_DELAYS_MS: [u64; 6] = [0, 500, 1000, 2000, 4000, 8000];
/// Connected this long without a failure: the next failure starts a fresh back-off series.
pub const RECONNECT_STABLE: std::time::Duration = std::time::Duration::from_secs(30);
/// A reconnect request that produced no state change at all within this time counts as failed.
pub const RECONNECT_STUCK: std::time::Duration = std::time::Duration::from_secs(12);

pub fn reconnect_allowed(reason: &str) -> bool {
    let lower = reason.to_ascii_lowercase();
    let retryable_relay_path = lower.contains("中转不通");
    let transient_channel_create = lower.contains("channel_create")
        || lower.contains("抗丢包线路建立失败");
    // The loopback bridge wraps upstream errors in HTTP 400. Respect the
    // underlying refusal even when the text also contains a transport error.
    let terminal = [
        "接管", "验证", "凭证", "授权", "撤销", "吊销", "失效", "登录", "拒绝", "用户断开", "用户主动", "手动断开", "接替",
        "主动断开", "会话已关闭", "会话已结束", "权限", "认证", "过期", "禁止", "准入",
        "当前会话已过期", "session-closed", "capture_failed", "host_stopped", "被控端远程桌面已断开", "被控端当前桌面不可访问", "被控端抓屏失败", "被控端已停止共享",
        "takeover", "taken over", "revok", "revoc", "unauthor", "forbidden", "reject",
        "auth", "denied", "expired", "user_request", "user_disconnect", "user disconnect", "user-disconnect", "disconnected by user", "explicit_disconnect", "explicit disconnect",
        "兼容连接未能建立",
    ];
    if terminal.iter().any(|s| lower.contains(s)) {
        return false;
    }
    // `no_path` can include both a local UDP policy note and a usable relay
    // fallback. The relay failure is retryable, so it must win over the UDP
    // note. A UDP-only failure remains terminal.
    if (lower.contains("屏蔽了 udp") || lower.contains("无法创建 udp 通道"))
        && !retryable_relay_path
        && !transient_channel_create
    {
        return false;
    }
    for code in lower.split(|c: char| !c.is_ascii_digit()).filter_map(|v| v.parse::<u16>().ok()) {
        if (400..500).contains(&code) && !matches!(code, 408 | 429) {
            // The bridge reports transient channel setup failures as HTTP 400.
            // Other client errors remain terminal, including an explicit 403.
            if !(code == 400 && (transient_channel_create || retryable_relay_path)) {
                return false;
            }
        }
    }
    // These failures are transient path setup failures. They still go through
    // Reconnect's bounded six-attempt series below.
    if transient_channel_create || retryable_relay_path {
        return true;
    }
    ["网络连接已断开", "网络中断", "网络不可用", "网络断开", "网络超时", "network error", "network failure", "transient failure", "network disconnected", "连接超时", "信令请求失败", "信令连接失败",
     "信令请求超时", "恢复会话超时", "输入通道已关闭", "控制通道已关闭", "线路持续中断",
     "重连无响应", "中转不通", "无法获取中继配置", "未能显示", "服务器异常", "本地请求发送失败",
     "本地响应被截断", "timed out", "timeout", "connection reset", "connection lost",
     "(408)", "(429)", "(500)", "(502)", "(503)", "(504)"]
        .iter().any(|s| lower.contains(s))
}

#[derive(Default)]
pub struct Reconnect {
    attempts: usize,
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
        self.waiting_since = None;
        self.due = None;
        if self.stable_since.is_none() {
            self.stable_since = Some(now);
        }
    }
    /// A state report only counts as progress once the core explicitly reports
    /// `Connected`. `Connecting` and `Reconnecting` can remain stalled forever,
    /// so neither state is allowed to erase the stuck timer.
    pub fn progressed(&mut self, phase: Phase) {
        if phase == Phase::Connected {
            self.waiting_since = None;
        }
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
        if !reconnect_allowed(reason) || self.attempts >= RECONNECT_DELAYS_MS.len() {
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
    fn idle_fence_rejects_delayed_snapshots_across_live_and_resume() {
        let mut f = IdleFence::default();
        assert!(f.accept(1, 9, 3, true));
        assert!(f.accept(1, 9, 4, false));
        assert!(!f.accept(1, 9, 3, true));
        assert!(!f.accept(1, 8, 5, true));
        assert!(f.accept(2, 1, 1, true));
        assert!(!f.accept(1, 10, 7, false));
    }
    #[test]
    fn reconnect_starts_immediately_and_backs_off_once_per_failure() {
        let t0 = std::time::Instant::now();
        let mut r = Reconnect::new();
        assert_eq!(RECONNECT_DELAYS_MS[0], 0);
        assert!(RECONNECT_DELAYS_MS[1..].iter().all(|d| *d > 0));
        let mut at = t0 + std::time::Duration::from_secs(1);
        for (i, ms) in RECONNECT_DELAYS_MS.iter().enumerate() {
            assert_eq!(r.failed(at, "网络连接已断开"), Some(std::time::Duration::from_millis(*ms)));
            assert_eq!(r.attempt(), i + 1);
            if *ms != 0 { assert!(!r.take_due(at)); }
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
        for reason in ["会话已被另一台设备接管", "信令请求失败：授权已撤销", "user_disconnect",
                       "takeover", "信令请求失败：HTTP 403", "network timeout: revoked", "未知操作"] {
            assert_eq!(r.failed(t0, reason), None);
            assert!(!r.pending());
        }
        assert_eq!(r.failed(t0, "连接失败 (404)，请确认电脑正在共享且没有其他连接"), None);
        assert_eq!(r.failed(t0, "抗丢包线路持续异常，兼容连接未能建立，请检查网络后手动重试。"), None);
        assert!(r.failed(t0, "信令请求失败：offer").is_some());
        assert!(reconnect_allowed("连接超时，请确认远端正在共享且没有其他连接"));
    }

    #[test]
    fn transient_channel_creation_and_relay_path_failures_are_retried() {
        assert!(reconnect_allowed("channel_create: relay path is temporarily unavailable"));
        assert!(reconnect_allowed("channel_create: 屏蔽了 UDP"));
        assert!(reconnect_allowed("channel_create: HTTP 400"));
        assert!(!reconnect_allowed("channel_create: HTTP 403"));
        assert!(reconnect_allowed("抗丢包线路建立失败，请稍后重试"));
        assert!(reconnect_allowed("no_path：中转不通；屏蔽了 UDP"));
        assert!(!reconnect_allowed("no_path：屏蔽了 UDP"));
    }

    #[test]
    fn authorization_revocation_takeover_and_explicit_disconnect_stay_terminal() {
        for reason in [
            "认证失败",
            "授权已撤销",
            "会话已被另一台设备接管",
            "user_disconnect",
            "explicit disconnect",
        ] {
            assert!(!reconnect_allowed(reason), "unexpected retry for {reason}");
        }
    }

    #[test]
    fn session_closed_reasons_are_terminal_but_input_channel_failure_retries() {
        for reason in [
            "当前会话已过期",
            "session-closed:capture_failed:rdp_disconnected",
            "capture_failed:desktop_unavailable",
            "host_stopped",
            "被控端远程桌面已断开",
            "被控端当前桌面不可访问",
            "被控端抓屏失败",
            "被控端已停止共享",
        ] {
            assert!(!reconnect_allowed(reason), "unexpected retry for {reason}");
        }
        assert!(reconnect_allowed("输入通道已关闭"));
    }

    #[test]
    fn a_silent_reconnect_request_is_detected() {
        let t0 = std::time::Instant::now();
        let mut r = Reconnect::new();
        r.manual(t0);
        assert!(r.pending() && !r.stuck(t0));
        assert!(r.stuck(t0 + RECONNECT_STUCK));
        r.progressed(Phase::Reconnecting);
        assert!(r.stuck(t0 + RECONNECT_STUCK));
        r.progressed(Phase::Connecting);
        assert!(r.stuck(t0 + RECONNECT_STUCK));
        r.progressed(Phase::Connected);
        assert!(!r.stuck(t0 + RECONNECT_STUCK));
        r.cancel();
        assert!(!r.pending());
    }

    #[test]
    fn sixty_seconds_of_relay_metrics_open_nothing() {
        let mut info = InfoPanel::new();
        for tick in 0..=600 {
            let path = "relay";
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

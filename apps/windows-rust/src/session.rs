use crate::{
    SessionWindow,
    keyboard, native,
    sessioninfo::{self, InfoPanel, Phase},
    viewer::{self, Command, Manager},
};
use serde_json::Value;
use slint::{
    ComponentHandle, Timer, TimerMode,
    winit_030::{EventResult, WinitWindowAccessor, winit},
};
use std::{
    cell::{Cell, RefCell},
    collections::{BTreeMap, VecDeque},
    rc::Rc,
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, AtomicU8, AtomicU32, AtomicU64, Ordering},
        mpsc::{self, SyncSender},
    },
    time::{Duration, Instant},
};
use winit::platform::scancode::PhysicalKeyExtScancode;

thread_local! {
    static NATIVE_TOUCH_DRAINS: RefCell<BTreeMap<isize, Rc<dyn Fn()>>> = RefCell::new(BTreeMap::new());
}

const VIEWER_LOG_LIMIT: u64 = 4 * 1024 * 1024;
const VIEWER_LOG_RETENTION_DAYS: i64 = 7;

fn local_log_path() -> std::path::PathBuf {
    let base = std::env::var_os("LOCALAPPDATA")
        .filter(|value| !value.is_empty())
        .map(std::path::PathBuf::from)
        .unwrap_or_else(std::env::temp_dir);
    base.join("VeloDesk").join("logs")
}

fn clean_old_viewer_logs(directory: &std::path::Path) {
    let Ok(entries) = std::fs::read_dir(directory) else {
        return;
    };
    let cutoff = chrono::Local::now().date_naive() - chrono::Duration::days(VIEWER_LOG_RETENTION_DAYS);
    for entry in entries.flatten() {
        let name = entry.file_name();
        let Some(name) = name.to_str() else { continue };
        let Some(date) = name.strip_prefix("viewer-").and_then(|s| s.strip_suffix(".log")) else { continue };
        let Ok(date) = chrono::NaiveDate::parse_from_str(date, "%Y%m%d") else { continue };
        if date < cutoff {
            let _ = std::fs::remove_file(entry.path());
        }
    }
}

#[derive(Clone)]
struct ViewerLogger {
    local: SyncSender<String>,
    upload: crate::diagnostics::Upload,
}

fn start_viewer_logger(upload: crate::diagnostics::Upload) -> ViewerLogger {
    let (tx, rx) = mpsc::sync_channel::<String>(128);
    let _ = std::thread::Builder::new()
        .name("viewer-log-writer".into())
        .spawn(move || {
            let directory = local_log_path();
            if std::fs::create_dir_all(&directory).is_err() {
                return;
            }
            clean_old_viewer_logs(&directory);
            while let Ok(line) = rx.recv() {
                let now = chrono::Local::now();
                let path = directory.join(format!("viewer-{}.log", now.format("%Y%m%d")));
                let line = format!("{} {}\n", now.format("%H:%M:%S%.3f"), line);
                let Ok(metadata) = std::fs::metadata(&path) else {
                    if !path.exists() {
                        if let Ok(mut file) = std::fs::OpenOptions::new().create(true).append(true).open(&path) {
                            use std::io::Write;
                            if metadata_len(&path) == Some(0) { let _ = file.write_all(line.as_bytes()); }
                        }
                    }
                    continue;
                };
                if metadata.len() >= VIEWER_LOG_LIMIT || metadata.len().saturating_add(line.len() as u64) > VIEWER_LOG_LIMIT {
                    continue;
                }
                if let Ok(mut file) = std::fs::OpenOptions::new().append(true).open(&path) {
                    use std::io::Write;
                    let _ = file.write_all(line.as_bytes());
                }
            }
        });
    ViewerLogger { local: tx, upload }
}

fn metadata_len(path: &std::path::Path) -> Option<u64> {
    std::fs::metadata(path).ok().map(|metadata| metadata.len())
}

fn queue_viewer_log(
    tx: &ViewerLogger,
    event: &str,
    phase: &str,
    path: &str,
    health: i32,
    rtt: Option<f64>,
    fps: Option<f64>,
    frozen: bool,
    reconnects: usize,
    reason: &str,
) {
    let metric = |value: Option<f64>| value.filter(|v| v.is_finite()).map(|v| format!("{v:.1}")).unwrap_or_else(|| "-".into());
    let line = format!(
        "{event} phase={phase} path={path} network_health={health} rtt={} fps={} frozen={} reconnects={reconnects} reason={reason}",
        metric(rtt), metric(fps), frozen as u8
    );
    tx.upload.record(line.clone(), event != "VIEWER_SAMPLE");
    if let Err(error) = tx.local.try_send(line) { eprintln!("VIEWER_DIAG local_log_queue_failed error={error}"); }
}

fn diagnostic_report(
    shared: &viewer::Shared,
    ui: &SessionWindow,
    reconnect_attempts: usize,
) -> String {
    let snapshot = shared.lifecycle.lock().expect("lifecycle mutex").clone();
    let current_gen = snapshot
        .as_ref()
        .map(|s| s.generation)
        .unwrap_or_else(|| shared.generation());
    let stats = shared
        .stats
        .lock()
        .expect("stats mutex")
        .clone()
        .filter(|s| s.generation == current_gen);
    let fallback_state = if ui.get_failed() { 3 } else if ui.get_connected() { 1 } else { 0 };
    let state_code = snapshot.as_ref().map(|s| s.state_code).unwrap_or(fallback_state);
    let phase = snapshot
        .as_ref()
        .map(|s| s.phase.clone())
        .unwrap_or_else(|| match state_code {
            1 => "connected".into(),
            2 => "reconnecting".into(),
            3 => "failed".into(),
            4 => "ended".into(),
            _ => "connecting".into(),
        });
    let status = ui.get_status().to_string();
    let last_error = snapshot
        .as_ref()
        .map(|s| s.last_error.clone())
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| if state_code == 3 { status.clone() } else { String::new() });
    let metadata = snapshot
        .as_ref()
        .map(|s| s.metadata.clone())
        .unwrap_or_else(|| serde_json::json!({
            "view_only": ui.get_view_only(),
            "quality_index": ui.get_quality_index(),
        }));
    let timeline = snapshot
        .as_ref()
        .map(|s| s.timeline.clone())
        .unwrap_or_default();
    let native_stats = stats.as_ref().map(|s| serde_json::json!({
        "rtt": s.rtt,
        "fps": s.fps,
        "mbps": s.mbps,
        "total_bytes": s.total_bytes,
        "loss_percent": s.loss_percent,
        "dropped": s.dropped,
        "width": s.width,
        "height": s.height,
        "path": s.path,
        "hardware": s.hardware,
        "relayed": s.relayed,
        "idle": s.idle,
        "generation": s.generation,
        "idle_epoch": s.idle_epoch,
        "idle_revision": s.idle_revision,
        "diagnostics": s.diagnostics,
    }));
    let last_diagnostics = shared
        .last_diagnostics
        .lock()
        .expect("last diagnostics mutex")
        .clone()
        .unwrap_or_else(|| "unknown".into());
    serde_json::to_string_pretty(&serde_json::json!({
        "state_code": state_code,
        "phase": phase,
        "status": status,
        "last_error": last_error,
        "reconnect_attempts": snapshot.as_ref().map(|s| s.reconnect_attempts).unwrap_or(reconnect_attempts),
        "generation": current_gen,
        "metadata": metadata,
        "timeline": timeline,
        "stats_available": native_stats.is_some(),
        "native_stats": native_stats.unwrap_or_else(|| serde_json::Value::String("unknown".into())),
        "last_diagnostics": last_diagnostics,
    })).expect("diagnostic JSON")
}

fn network_summary(rtt: f64, fps: f64) -> String {
    let rtt = if rtt.is_finite() && rtt >= 0. {
        format!("RTT {:.0}ms", rtt)
    } else {
        "RTT 未测量".to_owned()
    };
    let fps = if fps.is_finite() && fps >= 0. {
        format!("{:.0} FPS", fps)
    } else {
        "FPS 未测量".to_owned()
    };
    format!("{rtt} · {fps}")
}

fn visible_freeze_age(
    now: Instant,
    last_frame: Option<Instant>,
    live_since: Option<Instant>,
) -> Option<Duration> {
    let newest = match (last_frame, live_since) {
        (Some(frame), Some(live)) => Some(frame.max(live)),
        (frame, None) => frame,
        (None, live) => live,
    }?;
    Some(now.saturating_duration_since(newest))
}

fn format_bytes(bytes: u64) -> String {
    const KB: f64 = 1024.0;
    const MB: f64 = 1024.0 * 1024.0;
    const GB: f64 = 1024.0 * 1024.0 * 1024.0;
    let b = bytes as f64;
    if b < MB {
        format!("{:.0} KB", b / KB)
    } else if b < 100.0 * MB {
        format!("{:.1} MB", b / MB)
    } else if b < GB {
        format!("{:.0} MB", b / MB)
    } else {
        format!("{:.2} GB", b / GB)
    }
}

fn format_bandwidth_usage(mbps: f64, session_bytes: u64, today_bytes: u64) -> String {
    let rate = if !mbps.is_finite() || mbps < 0.0 {
        "-- Mbps".to_owned()
    } else if mbps < 1.0 {
        format!("{:.0} KB/s", mbps * 125.0)
    } else {
        format!("{:.1} Mbps", mbps)
    };
    format!(
        "{rate} · 本次 {} / 今日 {}",
        format_bytes(session_bytes),
        format_bytes(today_bytes)
    )
}

fn evaluate_smoothness(stats: &viewer::Stats, dropped_delta: u64) -> i32 {
    // Desktop FPS follows screen changes. Even one large refresh can raise Mbps
    // without sustained motion, so neither value establishes congestion.
    if (stats.rtt.is_finite() && stats.rtt >= 180.0)
        || (stats.loss_percent.is_finite() && stats.loss_percent >= 12.0)
        || dropped_delta >= 8
    {
        2
    } else if (stats.rtt.is_finite() && stats.rtt >= 110.0)
        || (stats.loss_percent.is_finite() && stats.loss_percent >= 3.0)
        || dropped_delta >= 3
    {
        1
    } else {
        0
    }
}

#[derive(Default)]
struct NetworkHealth {
    level: i32,
    recent: [Option<i32>; 2],
    last_dropped: Option<(u64, u64)>,
}

impl NetworkHealth {
    fn update(
        &mut self,
        connected: bool,
        reconnecting_or_frozen: bool,
        sample: Option<&viewer::Stats>,
    ) -> (i32, &'static str) {
        if reconnecting_or_frozen {
            self.level = 2;
            self.recent = [None; 2];
            self.last_dropped = None;
        } else if !connected {
            *self = Self::default();
            return (1, "连接中");
        } else if let Some(stats) = sample {
            let dropped = match self.last_dropped.replace((stats.generation, stats.dropped)) {
                Some((generation, total)) if generation == stats.generation => stats.dropped.saturating_sub(total),
                _ => {
                    self.recent = [None; 2];
                    0
                }
            };
            let level = evaluate_smoothness(stats, dropped);
            let [last, older] = self.recent;
            // Cross a threshold only if both latest samples exceed it, or all
            // three latest samples are below it. Timer ticks alone never count.
            if let Some(last) = last {
                self.level = self.level.max(level.min(last));
                if let Some(older) = older {
                    self.level = self.level.min(level.max(last).max(older));
                }
            }
            self.recent = [Some(level), last];
        }
        (self.level, ["流畅", "一般", "卡顿"][self.level as usize])
    }
}

fn traffic_usage_path() -> std::path::PathBuf {
    let base = std::env::var_os("LOCALAPPDATA")
        .filter(|value| !value.is_empty())
        .map(std::path::PathBuf::from)
        .unwrap_or_else(std::env::temp_dir);
    base.join("VeloDesk").join("traffic-usage.json")
}

struct DailyTrafficTracker {
    path: std::path::PathBuf,
    date: String,
    prior_today_bytes: u64,
    last_session_bytes: u64,
    last_saved_today_bytes: u64,
    last_save_at: Instant,
}

impl DailyTrafficTracker {
    fn new(path: std::path::PathBuf) -> Self {
        let today = chrono::Local::now().format("%Y-%m-%d").to_string();
        let prior_today_bytes = Self::load_for_date(&path, &today);
        Self {
            path,
            date: today,
            prior_today_bytes,
            last_session_bytes: 0,
            last_saved_today_bytes: prior_today_bytes,
            last_save_at: Instant::now(),
        }
    }

    fn load_for_date(path: &std::path::Path, today: &str) -> u64 {
        let Ok(raw) = std::fs::read(path) else {
            return 0;
        };
        let Ok(val) = serde_json::from_slice::<Value>(&raw) else {
            return 0;
        };
        if val["date"].as_str() == Some(today) {
            val["bytes"].as_u64().unwrap_or(0)
        } else {
            0
        }
    }

    fn update(&mut self, session_bytes: u64) -> u64 {
        let today = chrono::Local::now().format("%Y-%m-%d").to_string();
        let delta = session_bytes.saturating_sub(self.last_session_bytes);
        if today != self.date {
            self.flush();
            self.date = today;
            self.prior_today_bytes = Self::load_for_date(&self.path, &self.date);
            self.last_saved_today_bytes = self.prior_today_bytes;
            self.prior_today_bytes = self.prior_today_bytes.saturating_add(delta);
        } else {
            self.prior_today_bytes = self.prior_today_bytes.saturating_add(delta);
        }
        self.last_session_bytes = session_bytes;
        if self.last_save_at.elapsed() >= Duration::from_secs(10)
            && self.prior_today_bytes != self.last_saved_today_bytes
        {
            self.flush();
        }
        self.prior_today_bytes
    }

    fn flush(&mut self) {
        if self.prior_today_bytes == self.last_saved_today_bytes {
            return;
        }
        if let Some(parent) = self.path.parent() {
            let _ = std::fs::create_dir_all(parent);
        }
        let body = serde_json::json!({
            "date": self.date,
            "bytes": self.prior_today_bytes,
        });
        if let Ok(data) = serde_json::to_vec(&body) {
            let tmp = self.path.with_extension("json.tmp");
            if std::fs::write(&tmp, data).is_ok() {
                if std::fs::rename(&tmp, &self.path).is_ok() {
                    self.last_saved_today_bytes = self.prior_today_bytes;
                    self.last_save_at = Instant::now();
                } else {
                    let _ = std::fs::remove_file(&tmp);
                }
            }
        }
    }
}

pub struct Panel {
    ui: SessionWindow,
    timer: Timer,
    closed: Rc<Cell<bool>>,
    closed_signal: Arc<AtomicBool>,
    clip_sync: Option<Rc<RefCell<crate::clipboard::ClipboardSync>>>,
    cancel_hook: Rc<RefCell<Option<native::PointerCancelHook>>>,
    touch_hwnd: Rc<Cell<isize>>,
    traffic: Rc<RefCell<DailyTrafficTracker>>,
    manager: Option<Manager>,
    diagnostics: crate::diagnostics::Upload,
    _high_res_timer: native::HighResTimer,
}
#[derive(Default)]
struct Moves {
    sent: Option<(Instant, (i32, i32))>,
    pending: Option<(i32, i32)>,
}

impl Moves {
    // Keep the first deadline even when the mouse reports faster than the wire rate.
    fn queue(&mut self, now: Instant, pt: (i32, i32)) -> Option<Duration> {
        self.pending = None;
        if let Some((at, last)) = self.sent {
            let elapsed = now.duration_since(at);
            if last == pt && elapsed < Duration::from_millis(8) {
                return None;
            }
            if elapsed < Duration::from_millis(8) {
                self.pending = Some(pt);
                return Some(Duration::from_millis(8) - elapsed);
            }
        }
        self.sent = Some((now, pt));
        Some(Duration::ZERO)
    }
}

fn send_move(tx: &mpsc::Sender<Command>, ui: &SessionWindow, (x, y): (i32, i32)) {
    let mut p = x.to_le_bytes().to_vec();
    p.extend_from_slice(&y.to_le_bytes());
    send(tx, Command::Wire(viewer::wire(2, &p)), ui);
}

const TOUCH_UPDATE: u8 = 0;
const TOUCH_DOWN: u8 = 1;
const TOUCH_UP: u8 = 2;
const TOUCH_CANCEL: u8 = 3;
const MAX_TOUCH_CONTACTS: usize = 10;
const CAPABILITY_TEXT_EDITABLE: u64 = 256;

#[derive(Default)]
struct TouchTracker {
    active: BTreeMap<u64, (u16, i32, i32)>,
}

impl TouchTracker {
    fn is_empty(&self) -> bool {
        self.active.is_empty()
    }

    fn contains(&self, raw_id: u64) -> bool {
        self.active.contains_key(&raw_id)
    }

    fn last_pos(&self, raw_id: u64) -> Option<(i32, i32)> {
        self.active.get(&raw_id).map(|&(_, x, y)| (x, y))
    }

    fn alloc_id(&self) -> Option<u16> {
        (1..=MAX_TOUCH_CONTACTS as u16)
            .find(|cand| !self.active.values().any(|&(id, _, _)| id == *cand))
    }

    fn clamp(size: (u32, u32), x: i32, y: i32) -> Option<(i32, i32)> {
        if size.0 == 0 || size.1 == 0 {
            return None;
        }
        let max_x = size.0.saturating_sub(1).min(i32::MAX as u32) as i32;
        let max_y = size.1.saturating_sub(1).min(i32::MAX as u32) as i32;
        Some((x.clamp(0, max_x), y.clamp(0, max_y)))
    }

    fn encode_frame(entries: &[(u16, u8, i32, i32)]) -> Option<Vec<u8>> {
        if entries.is_empty() || entries.len() > MAX_TOUCH_CONTACTS {
            return None;
        }
        let mut out = Vec::with_capacity(1 + entries.len() * 12);
        out.push(entries.len() as u8);
        for &(id, state, x, y) in entries {
            out.extend_from_slice(&id.to_le_bytes());
            out.push(state);
            out.push(0); // reserved: must be 0
            out.extend_from_slice(&x.to_le_bytes());
            out.extend_from_slice(&y.to_le_bytes());
        }
        Some(out)
    }

    fn update(
        &mut self,
        raw_id: u64,
        state: u8,
        x: i32,
        y: i32,
        size: (u32, u32),
    ) -> Option<Vec<u8>> {
        let (cx, cy) = Self::clamp(size, x, y)?;
        match state {
            TOUCH_DOWN => {
                if let Some(entry) = self.active.get_mut(&raw_id) {
                    entry.1 = cx;
                    entry.2 = cy;
                } else {
                    let wire_id = self.alloc_id()?;
                    self.active.insert(raw_id, (wire_id, cx, cy));
                }
            }
            TOUCH_UPDATE => {
                let entry = self.active.get_mut(&raw_id)?;
                if entry.1 == cx && entry.2 == cy {
                    return None;
                }
                entry.1 = cx;
                entry.2 = cy;
            }
            TOUCH_UP | TOUCH_CANCEL => {
                let entry = self.active.get_mut(&raw_id)?;
                entry.1 = cx;
                entry.2 = cy;
            }
            _ => return None,
        }

        let mut frame = Vec::with_capacity(self.active.len());
        for (&k, &(wire_id, px, py)) in &self.active {
            let s = if k == raw_id { state } else { TOUCH_UPDATE };
            frame.push((wire_id, s, px, py));
        }
        if state == TOUCH_UP || state == TOUCH_CANCEL {
            self.active.remove(&raw_id);
        }
        Self::encode_frame(&frame)
    }

    fn cancel_all(&mut self) -> Option<Vec<u8>> {
        if self.active.is_empty() {
            return None;
        }
        let frame: Vec<(u16, u8, i32, i32)> = self
            .active
            .values()
            .map(|&(id, x, y)| (id, TOUCH_CANCEL, x, y))
            .collect();
        self.active.clear();
        Self::encode_frame(&frame)
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum TouchRoute {
    LocalUi,
    Native,
    MouseFallback,
    Ignored,
}

#[derive(Clone, Copy)]
struct FallbackTouch {
    id: u64,
    down: (i32, i32),
    last: (i32, i32),
    scrolled: bool,
}

#[derive(Default)]
struct TouchKeyboard {
    finger: Option<(u64, f64, f64)>,
    pending: Option<Instant>,
    editable: Option<bool>,
    last_applied_seq: u64,
    tap_baseline_seq: u64,
    anchor: Option<(i32, i32)>,
    pane: Option<windows::UI::ViewManagement::InputPane>,
    opened: Option<Instant>,
    next_check: Option<Instant>,
    reacquire_at: Option<Instant>,
    reacquire_backoff: Duration,
    show_request: bool,
    visible: bool,
    dismissed: bool,
}

fn keyboard_lift(y: f32, top: f32, height: f32) -> f32 {
    (y + 56.0 - top).clamp(0.0, (height - top).max(0.0))
}

impl TouchKeyboard {
    fn contact(&mut self, id: u64, state: u8, x: f64, y: f64, first: bool) -> bool {
        if state == TOUCH_DOWN {
            self.pending = None;
            self.finger = first.then_some((id, x, y));
            return false;
        }
        let Some((finger, sx, sy)) = self.finger else { return false };
        if id != finger || state == TOUCH_CANCEL || (x - sx).hypot(y - sy) > 12.0 {
            self.finger = None;
            return false;
        }
        if state == TOUCH_UP {
            self.finger = None;
            return true;
        }
        false
    }

    fn tap(&mut self, pt: (i32, i32)) {
        self.anchor = Some(pt);
        self.pending = Some(Instant::now());
        self.editable = None;
        self.tap_baseline_seq = self.last_applied_seq;
    }

    fn on_cursor(&mut self, applied: u64, text_editable: bool) {
        self.last_applied_seq = applied;
        if self.pending.is_some() && applied > self.tap_baseline_seq {
            self.editable = Some(text_editable);
        }
    }

    fn cancel_pending(&mut self) {
        self.pending = None;
        self.editable = None;
    }

    fn update_occlusion(&mut self, occupied: bool) -> bool {
        if occupied {
            self.visible = true;
            false
        } else {
            let was_visible = self.visible;
            self.visible = false;
            if was_visible {
                self.dismissed = true;
                self.cancel_pending();
            }
            was_visible
        }
    }

    fn preserve_focus_loss(session_foreground: bool, touch_keyboard_foreground: bool) -> bool {
        session_foreground || touch_keyboard_foreground
    }

    fn decision(&mut self, now: Instant) -> Option<bool> {
        let age = now.duration_since(self.pending?);
        // Allow the host's asynchronous UI Automation focus check to settle.
        if age > Duration::from_secs(3) {
            self.pending = None;
            return None;
        }
        let editable = self.editable?;
        if age < Duration::from_millis(if editable { 150 } else { 450 }) {
            return None;
        }
        self.pending = None;
        self.show_request = editable;
        Some(editable)
    }

    fn close(&mut self, ui: &SessionWindow, hide: bool) {
        if let Some(pane) = self.pane.take() {
            if hide {
                match pane.TryHide() {
                    Ok(true) => {}
                    Ok(false) => {
                        let already_closed = matches!(
                            pane.OccludedRect(),
                            Ok(r) if r.Width <= 0. || r.Height <= 0.
                        );
                        if !already_closed {
                            ui.set_keyboard_error("Windows 未收起触摸键盘".into());
                        }
                    }
                    Err(e) => {
                        ui.set_keyboard_error(format!("收起触摸键盘失败 {e}").into());
                    }
                }
            }
            ui.window().with_winit_window(|w| w.set_ime_allowed(ui.get_text_open()));
        }
        native::set_ime_enabled(native::hwnd(ui), false);
        ui.set_keyboard_lift(0.);
        let last_applied_seq = self.last_applied_seq;
        *self = Self { last_applied_seq, ..Self::default() };
    }

    fn pane_failure(&mut self, ui: &SessionWindow, error: impl std::fmt::Display, retry: bool) {
        self.pane = None;
        self.visible = false;
        self.opened = None;
        self.next_check = None;
        self.anchor = if retry { self.anchor } else { None };
        self.show_request = retry && self.show_request;
        native::set_ime_enabled(native::hwnd(ui), false);
        ui.window().with_winit_window(|w| w.set_ime_allowed(false));
        ui.set_keyboard_lift(0.);
        ui.set_keyboard_error(format!("触摸键盘操作失败 {error}").into());
        if retry {
            let delay = if self.reacquire_backoff.is_zero() {
                Duration::from_millis(100)
            } else {
                (self.reacquire_backoff * 2).min(Duration::from_secs(2))
            };
            self.reacquire_backoff = delay;
            self.reacquire_at = Some(Instant::now() + delay);
        } else {
            self.reacquire_at = None;
            self.show_request = false;
        }
    }

    fn show(&mut self, ui: &SessionWindow) {
        self.pending = None;
        ui.set_keyboard_error("".into());
        let pane = match self.pane.take() {
            Some(pane) if !self.dismissed => {
                self.pane = Some(pane);
                return;
            }
            Some(pane) => pane,
            None => match native::touch_keyboard(native::hwnd(ui)) {
                Ok(pane) => pane,
                Err(e) => {
                    self.pane_failure(ui, e, true);
                    return;
                }
            },
        };
        ui.window().with_winit_window(|w| w.set_ime_allowed(true));
        native::set_ime_enabled(native::hwnd(ui), true);
        self.opened = Some(Instant::now());
        self.next_check = None;
        match pane.TryShow() {
            Ok(_) => {
                self.dismissed = false;
                self.pane = Some(pane);
                self.reacquire_at = None;
                self.reacquire_backoff = Duration::ZERO;
            }
            Err(e) => {
                drop(pane);
                self.pane_failure(ui, e, true);
            }
        }
    }

    fn tick(&mut self, ui: &SessionWindow, size: (u32, u32)) {
        let now = Instant::now();
        if !ui.get_connected() || ui.get_view_only() || ui.get_captured() || ui.get_text_open() {
            if self.pending.is_some() || self.pane.is_some() { self.close(ui, true); }
            return;
        }
        match self.decision(now) {
            Some(true) => self.show(ui),
            Some(false) => self.close(ui, true),
            None => {}
        }
        if self.pane.is_none()
            && self.show_request
            && self.reacquire_at.is_some_and(|at| now >= at)
        {
            self.show(ui);
        }
        let Some(pane) = self.pane.clone() else { return };
        if self.next_check.is_some_and(|t| now < t) { return; }
        self.next_check = Some(now + Duration::from_millis(80));
        match pane.OccludedRect() {
            Ok(r) if r.Height > 0. && r.Width > 0. => {
                self.update_occlusion(true);
                let hwnd = native::hwnd(ui);
                let (origin_x, origin_y, scale) = native::client_origin_and_scale(hwnd)
                    .unwrap_or((0.0, 0.0, ui.window().scale_factor() as f64));
                let vh = ui.get_viewport_height();
                // InputPane::OccludedRect is reported in screen coordinates. Convert into
                // window-local logical coordinates while handling both DIP and physical returns.
                let bottom_dip = (origin_y / scale) as f32 + vh;
                let bottom_phys = origin_y as f32 + vh * scale as f32;
                let rect_is_phys = scale > 1.05
                    && ((r.Y + r.Height) - bottom_phys).abs() + 24.0
                        < ((r.Y + r.Height) - bottom_dip).abs();
                let (rx, ry, rw) = if rect_is_phys && scale > 0.0 {
                    (
                        ((r.X as f64 - origin_x) / scale) as f32,
                        ((r.Y as f64 - origin_y) / scale) as f32,
                        (r.Width as f64 / scale) as f32,
                    )
                } else {
                    (
                        r.X - (origin_x / scale) as f32,
                        r.Y - (origin_y / scale) as f32,
                        r.Width,
                    )
                };
                if let (Some((x, y)), Some((ox, oy, sx, sy))) = (self.anchor, geometry(ui, size)) {
                    let ax = (ox + sx * x as f64) as f32;
                    let ay = (oy + sy * y as f64) as f32;
                    let lift = if ax >= rx && ax <= rx + rw {
                        keyboard_lift(ay, ry, vh)
                    } else { 0. };
                    if (lift - ui.get_keyboard_lift()).abs() > 0.5 { ui.set_keyboard_lift(lift); }
                }
            }
            Ok(_) => {
                self.update_occlusion(false);
                ui.set_keyboard_lift(0.);
            }
            Err(e) => {
                self.pane_failure(ui, e, true);
            }
        }
    }
}

struct Input {
    size: (u32, u32),
    mouse: (f64, f64),
    cursor: (i32, i32, bool),
    cursor_id: u32,
    images: BTreeMap<u32, Cursor>,
    fifo: VecDeque<u32>,
    scroll: (f64, f64),
    moves: Moves,
    buttons: [Option<(i32, i32)>; 5],
    mouse_in_video: bool,
    touch_supported: bool,
    keyboard: TouchKeyboard,
    touches: TouchTracker,
    touch_routes: BTreeMap<u64, TouchRoute>,
    fallback_touch: Option<FallbackTouch>,
    pending_touch_payload: Option<Vec<u8>>,
    last_touch_move_sent: Option<Instant>,
}
struct Cursor {
    w: u32,
    h: u32,
    hot: (u32, u32),
    scale: u32,
    parts: Vec<Option<Vec<u8>>>,
    image: Option<slint::Image>,
    bgra: Option<Vec<u8>>,
}
fn get(p: &[u8], at: usize, n: usize) -> u64 {
    let mut v = 0;
    for i in 0..n {
        v |= (p[at + i] as u64) << (8 * i);
    }
    v
}
fn compute_geometry(vw: f64, vh: f64, size: (u32, u32)) -> Option<(f64, f64, f64, f64)> {
    if size.0 == 0 || size.1 == 0 || vw <= 0. || vh <= 0. {
        return None;
    }
    let scale = (vw / size.0 as f64).min(vh / size.1 as f64);
    Some((
        (vw - size.0 as f64 * scale) / 2.,
        (vh - size.1 as f64 * scale) / 2.,
        scale,
        scale,
    ))
}

fn session_monitor(
    ui: &SessionWindow,
    target_monitor: Option<&winit::monitor::MonitorHandle>,
) -> Result<(u32, u32, u32), String> {
    let monitor = ui
        .window()
        .with_winit_window(|w| w.current_monitor().or_else(|| target_monitor.cloned()))
        .flatten()
        .or_else(|| target_monitor.cloned())
        .ok_or_else(|| "无法读取全屏窗口所在显示器的分辨率".to_string())?;
    let size = monitor.size();
    let dpi_percent = (monitor.scale_factor() * 100.0).round().clamp(100.0, 500.0) as u32;
    Ok((size.width, size.height, dpi_percent))
}

fn show_session(
    ui: &SessionWindow,
    target_monitor: Option<winit::monitor::MonitorHandle>,
) -> Result<(), String> {
    if let Some(ref m) = target_monitor {
        ui.window().with_winit_window(|w| {
            w.set_fullscreen(Some(winit::window::Fullscreen::Borderless(Some(m.clone()))));
        });
    } else {
        ui.window().set_fullscreen(true);
    }
    ui.set_is_fullscreen(true);
    ui.set_is_maximized(false);
    ui.show().map_err(|e| e.to_string())?;
    if let Some(m) = target_monitor {
        ui.window().with_winit_window(|w| {
            w.set_fullscreen(Some(winit::window::Fullscreen::Borderless(Some(m))));
        });
    } else {
        ui.window().set_fullscreen(true);
    }
    Ok(())
}

fn geometry(ui: &SessionWindow, size: (u32, u32)) -> Option<(f64, f64, f64, f64)> {
    compute_geometry(
        ui.get_viewport_width() as f64,
        ui.get_viewport_height() as f64,
        size,
    )
}
// A drag ending over local controls still needs a release at its last desktop point.
fn button_point(
    held: &mut Option<(i32, i32)>,
    point: Option<(i32, i32)>,
    down: bool,
) -> Option<(i32, i32)> {
    if down {
        *held = point;
        point
    } else {
        held.take().map(|last| point.unwrap_or(last))
    }
}

fn over_toolbar(y: f64, height: f32) -> bool {
    y < height as f64
}

fn over_hud_handle(mx: f64, my: f64, viewport_width: f32, bar_height: f32) -> bool {
    bar_height <= 0.0
        && my >= 0.0
        && my < 24.0
        && (mx - viewport_width as f64 / 2.0).abs() < 48.0
}

fn map_point_strict(
    vx: f64,
    vy: f64,
    vw: f64,
    vh: f64,
    size: (u32, u32),
    mx: f64,
    my: f64,
) -> Option<(i32, i32)> {
    let (ox, oy, sx, sy) = compute_geometry(vw, vh, size)?;
    let rx = (mx - vx - ox) / sx;
    let ry = (my - vy - oy) / sy;
    if rx < 0. || ry < 0. || rx >= size.0 as f64 || ry >= size.1 as f64 {
        return None;
    }
    Some((rx.floor() as i32, ry.floor() as i32))
}

fn map_point_clamped(
    vx: f64,
    vy: f64,
    vw: f64,
    vh: f64,
    size: (u32, u32),
    mx: f64,
    my: f64,
) -> Option<(i32, i32)> {
    let (ox, oy, sx, sy) = compute_geometry(vw, vh, size)?;
    let rx = (mx - vx - ox) / sx;
    let ry = (my - vy - oy) / sy;
    let max_x = size.0.saturating_sub(1).min(i32::MAX as u32) as i32;
    let max_y = size.1.saturating_sub(1).min(i32::MAX as u32) as i32;
    Some((
        (rx.floor() as i32).clamp(0, max_x),
        (ry.floor() as i32).clamp(0, max_y),
    ))
}

fn point_strict(ui: &SessionWindow, size: (u32, u32), mx: f64, my: f64) -> Option<(i32, i32)> {
    map_point_strict(
        ui.get_viewport_x() as f64,
        ui.get_viewport_y() as f64,
        ui.get_viewport_width() as f64,
        ui.get_viewport_height() as f64,
        size,
        mx,
        my,
    )
}

fn point_clamped(ui: &SessionWindow, size: (u32, u32), mx: f64, my: f64) -> Option<(i32, i32)> {
    map_point_clamped(
        ui.get_viewport_x() as f64,
        ui.get_viewport_y() as f64,
        ui.get_viewport_width() as f64,
        ui.get_viewport_height() as f64,
        size,
        mx,
        my,
    )
}

fn send_mouse_button(
    tx: &mpsc::Sender<Command>,
    ui: &SessionWindow,
    (x, y): (i32, i32),
    index: u8,
    down: bool,
) {
    let mut p = x.to_le_bytes().to_vec();
    p.extend_from_slice(&y.to_le_bytes());
    p.push(index);
    p.push(down as u8);
    send(tx, Command::Wire(viewer::wire(3, &p)), ui);
}

fn send_wheel(tx: &mpsc::Sender<Command>, ui: &SessionWindow, (x, y): (i32, i32), dx: i32, dy: i32) {
    let dx = dx.clamp(-12000, 12000);
    let dy = dy.clamp(-12000, 12000);
    if dx == 0 && dy == 0 {
        return;
    }
    let mut p = x.to_le_bytes().to_vec();
    p.extend_from_slice(&y.to_le_bytes());
    p.extend_from_slice(&dx.to_le_bytes());
    p.extend_from_slice(&dy.to_le_bytes());
    send(tx, Command::Wire(viewer::wire(4, &p)), ui);
}

fn keyboard_mode(
    connected: bool, focused: bool, view_only: bool, text_open: bool, captured: bool,
) -> keyboard::Mode {
    if !connected || !focused || view_only || text_open {
        keyboard::Mode::Off
    } else if captured {
        keyboard::Mode::Full
    } else {
        keyboard::Mode::WinOnly
    }
}

fn sync_keyboard(ui: &SessionWindow, tx: &mpsc::Sender<Command>) {
    let focused = ui.window().with_winit_window(|w| w.has_focus()).unwrap_or(false);
    let mode = keyboard_mode(
        ui.get_connected(), focused, ui.get_view_only(), ui.get_text_open(), ui.get_captured(),
    );
    let hwnd = native::hwnd(ui);
    if let Err(e) = keyboard::set(hwnd, mode, tx) {
        eprintln!("keyboard hook update failed: {e}");
        ui.set_status(e.into());
    }
    ui.set_captured(keyboard::is_full_active(hwnd));
}

fn stop_keyboard(ui: &SessionWindow) {
    ui.set_captured(false);
    if let Err(e) = keyboard::release_owner(native::hwnd(ui)) {
        eprintln!("keyboard hook release failed: {e}");
        ui.set_status(e.into());
    }
}

fn release_all_input(
    tx: &mpsc::Sender<Command>,
    ui: &SessionWindow,
    input: &mut Input,
) {
    keyboard::drain(native::hwnd(ui));
    let send_wire = ui.get_connected() && !ui.get_view_only();
    if let Some(payload) = input.touches.cancel_all() {
        if send_wire {
            send(tx, Command::Wire(viewer::wire(14, &payload)), ui);
        }
    }
    // Fallback touch never holds a mouse button during swipe; just clear local state.
    input.pending_touch_payload = None;
    input.last_touch_move_sent = None;
    input.fallback_touch = None;
    input.touch_routes.clear();
    input.keyboard.finger = None;
    input.keyboard.pending = None;
    input.moves = Moves::default();
    input.scroll = (0., 0.);
    input.buttons.fill(None);
    if send_wire {
        send(tx, Command::Release, ui);
    }
}

fn deactivate_input(tx: &mpsc::Sender<Command>, ui: &SessionWindow, input: &mut Input) {
    stop_keyboard(ui);
    release_all_input(tx, ui, input);
}

fn disconnect_input(tx: &mpsc::Sender<Command>, ui: &SessionWindow, input: &mut Input) {
    deactivate_input(tx, ui, input);
    ui.set_connected(false);
}

fn handle_cancel_flags(
    flags: u8,
    tx: &mpsc::Sender<Command>,
    ui: &SessionWindow,
    input: &mut Input,
    move_timer: Option<&Timer>,
    touch_move_timer: &Timer,
) {
    if flags == 0 {
        return;
    }
    if let Some(mt) = move_timer {
        mt.stop();
    }
    touch_move_timer.stop();
    if flags & native::FLAG_APP_DEACTIVATE != 0 {
        deactivate_input(tx, ui, input);
        return;
    }
    if flags & native::FLAG_POINTER_CANCEL != 0 {
        let had_active = !input.touches.is_empty()
            || input.fallback_touch.is_some()
            || input.buttons.iter().any(Option::is_some);
        if let Some(payload) = input.touches.cancel_all() {
            if ui.get_connected() && !ui.get_view_only() {
                send(tx, Command::Wire(viewer::wire(14, &payload)), ui);
            }
        }
        input.pending_touch_payload = None;
        input.last_touch_move_sent = None;
        input.fallback_touch = None;
        input.touch_routes.clear();
        input.keyboard.finger = None;
        if had_active {
            input.buttons.fill(None);
            if ui.get_connected() && !ui.get_view_only() {
                keyboard::drain(native::hwnd(ui));
                send(tx, Command::Release, ui);
            }
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn process_touch_event(
    u: &SessionWindow,
    event_input: &Rc<RefCell<Input>>,
    event_tx: &mpsc::Sender<Command>,
    event_touch_move_timer: &Rc<Timer>,
    move_timer: Option<&Timer>,
    info_event: &Rc<RefCell<InfoPanel>>,
    id: u64,
    phase: winit::event::TouchPhase,
    lx: f64,
    ly: f64,
    from_native: bool,
) -> EventResult {
    if !u.get_surface() {
        u.set_surface(true);
    }
    let dispatch_local = |p: winit::event::TouchPhase, x: f64, y: f64| {
        if !from_native {
            return;
        }
        let pos = slint::LogicalPosition::new(x as f32, y as f32);
        match p {
            winit::event::TouchPhase::Started => {
                u.window().dispatch_event(slint::platform::WindowEvent::PointerMoved { position: pos });
                u.window().dispatch_event(slint::platform::WindowEvent::PointerPressed {
                    position: pos,
                    button: slint::platform::PointerEventButton::Left,
                });
            }
            winit::event::TouchPhase::Moved => {
                u.window().dispatch_event(slint::platform::WindowEvent::PointerMoved { position: pos });
            }
            winit::event::TouchPhase::Ended => {
                u.window().dispatch_event(slint::platform::WindowEvent::PointerReleased {
                    position: pos,
                    button: slint::platform::PointerEventButton::Left,
                });
            }
            winit::event::TouchPhase::Cancelled => {
                u.window().dispatch_event(slint::platform::WindowEvent::PointerExited {});
            }
        }
    };
    if !u.get_connected() || u.get_view_only() {
        if from_native {
            dispatch_local(phase, lx, ly);
            return EventResult::PreventDefault;
        }
        return EventResult::Propagate;
    }
    let mut i = event_input.borrow_mut();
    let route = if phase == winit::event::TouchPhase::Started {
        if over_toolbar(ly, u.get_bar_height())
            || over_hud_handle(lx, ly, u.get_viewport_width(), u.get_bar_height())
        {
            i.touch_routes.insert(id, TouchRoute::LocalUi);
            drop(i);
            dispatch_local(phase, lx, ly);
            return if from_native { EventResult::PreventDefault } else { EventResult::Propagate };
        }
        if u.get_hud_visible() && !u.get_text_open() {
            u.set_hud_visible(false);
            u.set_more_open(false);
            if !u.get_surface() {
                i.touch_routes.insert(id, TouchRoute::Ignored);
                return EventResult::PreventDefault;
            }
        }
        if u.get_status_open() {
            u.set_status_open(false);
            info_event.borrow_mut().close_status();
            i.touch_routes.insert(id, TouchRoute::LocalUi);
            return EventResult::PreventDefault;
        }
        u.set_keyboard_error("".into());
        if let Some(mt) = move_timer {
            mt.stop();
        }
        i.moves = Moves::default();
        let size = i.size;
        if size.0 == 0 || size.1 == 0 {
            i.touch_routes.insert(id, TouchRoute::Ignored);
            return EventResult::PreventDefault;
        }
        let Some(_) = point_strict(u, size, lx, ly) else {
            i.touch_routes.insert(id, TouchRoute::Ignored);
            return EventResult::PreventDefault;
        };
        let r = if i.touch_supported {
            TouchRoute::Native
        } else {
            TouchRoute::MouseFallback
        };
        i.touch_routes.insert(id, r);
        r
    } else {
        match i.touch_routes.get(&id).copied() {
            Some(r) => r,
            None => return EventResult::PreventDefault,
        }
    };
    let ending = matches!(
        phase,
        winit::event::TouchPhase::Ended | winit::event::TouchPhase::Cancelled
    );
    if ending {
        i.touch_routes.remove(&id);
    }
    match route {
        TouchRoute::LocalUi => {
            drop(i);
            dispatch_local(phase, lx, ly);
            return if from_native { EventResult::PreventDefault } else { EventResult::Propagate };
        }
        TouchRoute::Ignored => return EventResult::PreventDefault,
        TouchRoute::Native => {
            let size = i.size;
            if size.0 == 0 || size.1 == 0 {
                return EventResult::PreventDefault;
            }
            let state = match phase {
                winit::event::TouchPhase::Started => TOUCH_DOWN,
                winit::event::TouchPhase::Moved => TOUCH_UPDATE,
                winit::event::TouchPhase::Ended => TOUCH_UP,
                winit::event::TouchPhase::Cancelled => TOUCH_CANCEL,
            };
            let pt = if state == TOUCH_DOWN {
                match point_strict(u, size, lx, ly) {
                    Some(p) => p,
                    None => return EventResult::PreventDefault,
                }
            } else if !i.touches.contains(id) {
                return EventResult::PreventDefault;
            } else {
                point_clamped(u, size, lx, ly)
                    .or_else(|| i.touches.last_pos(id))
                    .unwrap_or((0, 0))
            };
            let first = i.touches.is_empty();
            if i.keyboard.contact(id, state, lx, ly, first) {
                i.keyboard.tap(pt);
            }
            if state == TOUCH_UPDATE {
                if let Some(payload) = i.touches.update(id, state, pt.0, pt.1, size) {
                    let now = Instant::now();
                    let ready = i
                        .last_touch_move_sent
                        .is_none_or(|last| now.duration_since(last) >= Duration::from_millis(6));
                    if ready {
                        event_touch_move_timer.stop();
                        i.pending_touch_payload = None;
                        i.last_touch_move_sent = Some(now);
                        send(event_tx, Command::Wire(viewer::wire(14, &payload)), u);
                    } else {
                        let delay = Duration::from_millis(6)
                            - now.duration_since(i.last_touch_move_sent.unwrap());
                        i.pending_touch_payload = Some(payload);
                        if !event_touch_move_timer.running() {
                            let input_t = event_input.clone();
                            let tx_t = event_tx.clone();
                            let weak_t = u.as_weak();
                            event_touch_move_timer.start(TimerMode::SingleShot, delay, move || {
                                let Some(u) = weak_t.upgrade() else { return };
                                let mut i = input_t.borrow_mut();
                                if let Some(payload) = i.pending_touch_payload.take() {
                                    if u.get_connected() && !u.get_view_only() {
                                        i.last_touch_move_sent = Some(Instant::now());
                                        send(&tx_t, Command::Wire(viewer::wire(14, &payload)), &u);
                                    }
                                }
                            });
                        }
                    }
                }
            } else {
                event_touch_move_timer.stop();
                i.pending_touch_payload = None;
                i.last_touch_move_sent = None;
                if let Some(payload) = i.touches.update(id, state, pt.0, pt.1, size) {
                    send(event_tx, Command::Wire(viewer::wire(14, &payload)), u);
                }
            }
        }
        TouchRoute::MouseFallback => {
            let size = i.size;
            if size.0 == 0 || size.1 == 0 {
                return EventResult::PreventDefault;
            }
            match phase {
                winit::event::TouchPhase::Started => {
                    if i.fallback_touch.is_none() && i.buttons.iter().all(Option::is_none) {
                        if let Some(pt) = point_strict(u, size, lx, ly) {
                            // Do NOT hold left button on touch down: swipe must scroll, not select text.
                            i.fallback_touch = Some(FallbackTouch {
                                id,
                                down: pt,
                                last: pt,
                                scrolled: false,
                            });
                            send_move(event_tx, u, pt);
                        }
                    }
                }
                winit::event::TouchPhase::Moved => {
                    if let Some(ft) = i.fallback_touch.as_mut() {
                        if ft.id == id {
                            if let Some(pt) = point_clamped(u, size, lx, ly) {
                                let total_dx = (pt.0 - ft.down.0) as f64;
                                let total_dy = (pt.1 - ft.down.1) as f64;
                                if !ft.scrolled && total_dx.hypot(total_dy) >= 8.0 {
                                    ft.scrolled = true;
                                }
                                if ft.scrolled {
                                    let step_dx = pt.0 - ft.last.0;
                                    let step_dy = pt.1 - ft.last.1;
                                    if step_dx != 0 || step_dy != 0 {
                                        // Natural touch scrolling: dragging finger down (dy>0) scrolls content down/page up (+wheel).
                                        send_wheel(event_tx, u, ft.down, -step_dx * 3, step_dy * 3);
                                        ft.last = pt;
                                    }
                                }
                            }
                        }
                    }
                }
                winit::event::TouchPhase::Ended => {
                    if i.fallback_touch.map(|ft| ft.id) == Some(id) {
                        let ft = i.fallback_touch.take().unwrap();
                        if !ft.scrolled {
                            let pt = point_clamped(u, size, lx, ly).unwrap_or(ft.down);
                            i.keyboard.tap(pt);
                            send_move(event_tx, u, pt);
                            send_mouse_button(event_tx, u, pt, 0, true);
                            send_mouse_button(event_tx, u, pt, 0, false);
                        }
                    }
                }
                winit::event::TouchPhase::Cancelled => {
                    if i.fallback_touch.map(|ft| ft.id) == Some(id) {
                        i.fallback_touch = None;
                    }
                }
            }
        }
    }
    EventResult::PreventDefault
}

fn point(ui: &SessionWindow, input: &Input) -> Option<(i32, i32)> {
    let size = input.size;
    let (ox, oy, sx, sy) = geometry(ui, size)?;
    let (x, y) = input.mouse;
    if over_toolbar(y, ui.get_bar_height())
        || over_hud_handle(x, y, ui.get_viewport_width(), ui.get_bar_height())
    {
        return None;
    }
    let rx = (x - ui.get_viewport_x() as f64 - ox) / sx;
    let ry = (y - ui.get_viewport_y() as f64 - oy) / sy;
    if rx < 0. || ry < 0. || rx >= size.0 as f64 || ry >= size.1 as f64 {
        return None;
    }
    Some((rx.floor() as i32, ry.floor() as i32))
}
fn apply_local_cursor(ui: &SessionWindow, input: &Input, mx: f64, my: f64, in_video: bool, view_only: bool) {
    if !view_only && !ui.get_remote_shape() {
        return;
    }
    if in_video && !view_only && ui.get_connected() && input.cursor.2 {
        if let (Some(c), Some((_, _, sx, sy))) =
            (input.images.get(&input.cursor_id), geometry(ui, input.size))
        {
            if let Some(image) = &c.image {
                let s_x = sx * c.scale as f64 / 1024.;
                let s_y = sy * c.scale as f64 / 1024.;
                let lx = mx - ui.get_viewport_x() as f64;
                let ly = my - ui.get_viewport_y() as f64;
                ui.set_cursor_image(image.clone());
                ui.set_cursor_x((lx - c.hot.0 as f64 * s_x) as f32);
                ui.set_cursor_y((ly - c.hot.1 as f64 * s_y) as f32);
                ui.set_cursor_width((c.w as f64 * s_x) as f32);
                ui.set_cursor_height((c.h as f64 * s_y) as f32);
                ui.set_cursor_visible(true);
                ui.set_hide_local_cursor(true);
                return;
            }
        }
    }
    ui.set_hide_local_cursor(false);
}
fn send(tx: &mpsc::Sender<Command>, c: Command, ui: &SessionWindow) {
    if tx.send(c).is_err() {
        stop_keyboard(ui);
        ui.set_status("会话已结束".into());
        ui.set_connected(false);
    }
}
fn clamp_clipboard(text: &str) -> String {
    let cleaned: String = text.chars().filter(|&c| c != '\0').collect();
    if cleaned.encode_utf16().count() <= 32768 {
        return cleaned;
    }
    let marker = "\n...[已截断]...\n";
    let marker_u16 = marker.encode_utf16().count();
    let mut head_bytes = 0;
    let mut head_u16 = 0;
    for (idx, ch) in cleaned.char_indices() {
        let u = ch.len_utf16();
        if head_u16 + u > 4096 {
            break;
        }
        head_u16 += u;
        head_bytes = idx + ch.len_utf8();
    }
    let tail_budget = 32768usize.saturating_sub(head_u16 + marker_u16);
    let rest = &cleaned[head_bytes..];
    let mut tail_start = rest.len();
    let mut tail_u16 = 0;
    for (idx, ch) in rest.char_indices().rev() {
        let u = ch.len_utf16();
        if tail_u16 + u > tail_budget {
            break;
        }
        tail_u16 += u;
        tail_start = idx;
    }
    format!("{}{}{}", &cleaned[..head_bytes], marker, &rest[tail_start..])
}
fn pointer_kind_from_cursor(shape: u8, visible: bool) -> i32 {
    if !visible {
        -1
    } else {
        shape as i32
    }
}
fn winit_cursor_for_pointer_kind(kind: i32) -> Option<winit::window::CursorIcon> {
    use winit::window::CursorIcon;
    match kind {
        k if k < 0 => None,
        0 => Some(CursorIcon::Default),
        1 => Some(CursorIcon::Text),
        2 => Some(CursorIcon::Pointer),
        3 => Some(CursorIcon::Crosshair),
        4 => Some(CursorIcon::EwResize),
        5 => Some(CursorIcon::NsResize),
        6 => Some(CursorIcon::NwseResize),
        7 => Some(CursorIcon::NeswResize),
        8 => Some(CursorIcon::Move),
        9 => Some(CursorIcon::Wait),
        10 => Some(CursorIcon::Progress),
        11 => Some(CursorIcon::NotAllowed),
        12 => Some(CursorIcon::Help),
        // 13 is the protocol's custom-image marker.  The remaining standard
        // values mirror the Windows IDC_* fallbacks used for resize and
        // middle-button autoscroll cursors.
        14 => Some(CursorIcon::ContextMenu),
        15 => Some(CursorIcon::VerticalText),
        16 => Some(CursorIcon::Alias),
        17 => Some(CursorIcon::Copy),
        18 => Some(CursorIcon::NoDrop),
        19 => Some(CursorIcon::Grab),
        20 => Some(CursorIcon::Grabbing),
        21 => Some(CursorIcon::EResize),
        22 => Some(CursorIcon::NResize),
        23 => Some(CursorIcon::NeResize),
        24 => Some(CursorIcon::NwResize),
        25 => Some(CursorIcon::SResize),
        26 => Some(CursorIcon::SeResize),
        27 => Some(CursorIcon::SwResize),
        28 => Some(CursorIcon::WResize),
        29 => Some(CursorIcon::ColResize),
        30 => Some(CursorIcon::RowResize),
        31 => Some(CursorIcon::AllScroll),
        32 => Some(CursorIcon::ZoomIn),
        33 => Some(CursorIcon::ZoomOut),
        34 => Some(CursorIcon::NsResize), // IDC_SCROLLNS
        35 => Some(CursorIcon::EwResize), // IDC_SCROLLWE
        36 => Some(CursorIcon::AllScroll), // IDC_SCROLLALL
        37 => Some(CursorIcon::NResize), // IDC_SCROLLN
        38 => Some(CursorIcon::SResize), // IDC_SCROLLS
        39 => Some(CursorIcon::EResize), // IDC_SCROLLE
        40 => Some(CursorIcon::WResize), // IDC_SCROLLW
        41 => Some(CursorIcon::NwResize), // IDC_SCROLLNW
        42 => Some(CursorIcon::NeResize), // IDC_SCROLLNE
        43 => Some(CursorIcon::SeResize), // IDC_SCROLLSE
        44 => Some(CursorIcon::SwResize), // IDC_SCROLLSW
        _ => Some(CursorIcon::Default),
    }
}
fn is_standard_pointer_kind(kind: i32) -> bool {
    matches!(kind, 0..=12 | 14..=44)
}
fn native_custom_cursor(ui: &SessionWindow, input: &Input) -> Option<isize> {
    let kind = ui.get_pointer_kind();
    if !input.cursor.2 {
        return None;
    }
    let cursor = input.images.get(&input.cursor_id)?;
    if !cursor_uses_native_custom(kind, cursor.bgra.is_some()) {
        return None;
    }
    let bgra = cursor.bgra.as_deref()?;
    let (_, _, sx, sy) = geometry(ui, input.size)?;
    let scale = (sx * cursor.scale as f64 / 1024. * ui.window().scale_factor() as f64)
        .min(sy * cursor.scale as f64 / 1024. * ui.window().scale_factor() as f64);
    native::create_hcursor_from_premultiplied_bgra(
        cursor.w,
        cursor.h,
        cursor.hot.0,
        cursor.hot.1,
        bgra,
        scale,
    )
}
fn sync_system_cursor(ui: &SessionWindow, input: &Input) {
    let hwnd = native::hwnd(ui);
    if ui.get_view_only() || ui.get_remote_shape() {
        native::set_window_custom_cursor(hwnd, None);
        return;
    }
    let active = ui.get_connected()
        && input.mouse_in_video
        && !over_toolbar(input.mouse.1, ui.get_bar_height())
        && !ui.get_hud_visible()
        && !ui.get_more_open()
        && !ui.get_text_open();
    let kind = ui.get_pointer_kind();
    if !active {
        native::set_window_custom_cursor(hwnd, None);
    }
    let custom_cursor = (active && kind >= 0 && !is_standard_pointer_kind(kind))
        .then(|| native_custom_cursor(ui, input))
        .flatten();
    ui.window().with_winit_window(|w| {
        if !active || kind < 0 {
            w.set_cursor_visible(!kind.is_negative());
            w.set_cursor(winit::window::CursorIcon::Default);
        } else if is_standard_pointer_kind(kind) {
            native::set_window_custom_cursor(hwnd, None);
            w.set_cursor_visible(true);
            w.set_cursor(winit_cursor_for_pointer_kind(kind).unwrap_or(winit::window::CursorIcon::Default));
        } else if let Some(cursor) = custom_cursor {
            native::set_window_custom_cursor(hwnd, Some(cursor));
            w.set_cursor_visible(true);
        } else {
            native::set_window_custom_cursor(hwnd, None);
            w.set_cursor_visible(true);
            w.set_cursor(winit::window::CursorIcon::Default);
        }
    });
}
fn cursor_uses_native_custom(kind: i32, has_image: bool) -> bool {
    has_image && !is_standard_pointer_kind(kind)
}
fn cursor(ui: &SessionWindow, input: &mut Input, raw: &[u8]) -> Result<(), String> {
    if raw.len() < 24 {
        return Err("光标消息缺少头部".into());
    }
    let p = &raw[24..];
    match raw[5] {
        // Input always uses the welcome dimensions, even when video steps down.
        1 if p.len() == 8 => {
            input.size = (get(p, 0, 4) as u32, get(p, 4, 4) as u32);
            input.moves = Moves::default();
            input.keyboard.last_applied_seq = 0;
            input.keyboard.tap_baseline_seq = 0;
            input.keyboard.pending = None;
            input.keyboard.editable = None;
            return Ok(());
        }
        7 if p.len() == 20 => {
            let applied = get(p, 0, 8);
            let visible = p[17] != 0;
            ui.set_pointer_kind(pointer_kind_from_cursor(p[16], visible));
            input.cursor = (get(p, 8, 4) as i32, get(p, 12, 4) as i32, visible);
            let caps = get(p, 18, 2);
            input.touch_supported = (caps & 128) != 0;
            let text_editable = (caps & CAPABILITY_TEXT_EDITABLE) != 0;
            input.keyboard.on_cursor(applied, text_editable);
            if !text_editable {
                let had_pending = input.keyboard.pending.is_some();
                input.keyboard.cancel_pending();
                ui.set_keyboard_lift(0.);
                if had_pending && input.keyboard.pane.is_some() {
                    input.keyboard.close(ui, true);
                }
            }
            if !ui.get_view_only()
                && !ui.get_remote_shape()
                && ui.get_connected()
                && input.mouse_in_video
                && !over_toolbar(input.mouse.1, ui.get_bar_height())
                && !ui.get_hud_visible()
                && !ui.get_more_open()
                && !ui.get_text_open()
            {
                sync_system_cursor(ui, input);
            }
        }
        11 if p.len() >= 18 => {
            let id = get(p, 0, 4) as u32;
            let count = get(p, 16, 2) as usize;
            input.cursor_id = id;
            if count > 0 {
                let index = get(p, 14, 2) as usize;
                let w = get(p, 4, 2) as u32;
                let h = get(p, 6, 2) as u32;
                if w == 0 || h == 0 || w > 64 || h > 64 || count > 5 || index >= count {
                    return Err("光标图像尺寸或分片无效".into());
                }
                if !input.images.contains_key(&id) {
                    if input.fifo.len() == 64 {
                        let old = input.fifo.pop_front().expect("cursor cache");
                        input.images.remove(&old);
                    }
                    input.fifo.push_back(id);
                    input.images.insert(
                        id,
                        Cursor {
                            w,
                            h,
                            hot: (get(p, 8, 2) as u32, get(p, 10, 2) as u32),
                            scale: get(p, 12, 2) as u32,
                            parts: vec![None; count],
                            image: None,
                            bgra: None,
                        },
                    );
                }
                let c = input.images.get_mut(&id).unwrap();
                if c.parts.len() != count || c.w != w || c.h != h {
                    return Err("光标图像分片不一致".into());
                }
                c.parts[index] = Some(p[18..].to_vec());
                if c.parts.iter().all(Option::is_some) {
                    let mut pixels = c
                        .parts
                        .iter()
                        .flat_map(|v| v.as_ref().unwrap().iter().copied())
                        .collect::<Vec<_>>();
                    if pixels.len() != (w * h * 4) as usize {
                        return Err("光标图像字节数错误".into());
                    }
                    c.bgra = Some(pixels.clone());
                    for pixel in pixels.chunks_exact_mut(4) {
                        pixel.swap(0, 2);
                    }
                    let mut buffer = slint::SharedPixelBuffer::<slint::Rgba8Pixel>::new(w, h);
                    buffer.make_mut_bytes().copy_from_slice(&pixels);
                    c.image = Some(slint::Image::from_rgba8_premultiplied(buffer));
                }
            }
        }
        _ => {}
    }
    if !ui.get_view_only() && !ui.get_remote_shape() {
        sync_system_cursor(ui, input);
        return Ok(());
    }
    ui.set_cursor_visible(false);
    ui.set_hide_local_cursor(false);
    if let Some(c) = input.images.get(&input.cursor_id) {
        if let (Some(image), Some((ox, oy, sx, sy))) = (&c.image, geometry(ui, input.size)) {
            let s_x = sx * c.scale as f64 / 1024.;
            let s_y = sy * c.scale as f64 / 1024.;
            ui.set_cursor_image(image.clone());
            if input.mouse_in_video && ui.get_connected() && !ui.get_view_only() {
                let lx = input.mouse.0 - ui.get_viewport_x() as f64;
                let ly = input.mouse.1 - ui.get_viewport_y() as f64;
                ui.set_cursor_x((lx - c.hot.0 as f64 * s_x) as f32);
                ui.set_cursor_y((ly - c.hot.1 as f64 * s_y) as f32);
                ui.set_hide_local_cursor(input.cursor.2);
            } else {
                ui.set_cursor_x((ox + input.cursor.0 as f64 * sx - c.hot.0 as f64 * s_x) as f32);
                ui.set_cursor_y((oy + input.cursor.1 as f64 * sy - c.hot.1 as f64 * s_y) as f32);
                ui.set_hide_local_cursor(false);
            }
            ui.set_cursor_width((c.w as f64 * s_x) as f32);
            ui.set_cursor_height((c.h as f64 * s_y) as f32);
            ui.set_cursor_visible(input.cursor.2);
        }
    }
    Ok(())
}
impl Panel {
    pub fn new(
        admission: viewer::Admission,
        mut info: Value,
        name: String,
        quality: String,
        view_only: bool,
        target_monitor: Option<winit::monitor::MonitorHandle>,
    ) -> Result<Self, String> {
        let fixture = info["fixture"].as_bool() == Some(true);
        let bridge = &admission.bridge;
        let fixture_report = info["fixtureReport"].as_str().map(std::path::PathBuf::from);
        let fixture_seconds = info["fixtureSeconds"].as_u64().unwrap_or(12);
        if !info.is_object() {
            return Err("viewer info 无效".into());
        }
        let diagnostics = crate::diagnostics::Upload::start(bridge.clone(), info["handle"].as_str().expect("validated handle").to_owned(), info["diagnosticSession"].as_str().unwrap_or_default().to_owned(), info["diagnosticScope"].as_str().unwrap_or_default().to_owned())?;
        let logger = start_viewer_logger(diagnostics.clone());
        let command_diagnostics = diagnostics.clone();
        let command_bridge = bridge.clone();
        queue_viewer_log(&logger, "VIEWER_SESSION_OPEN", "connecting", "unknown", 0, None, None, false, 0, "session_open");
        let ui = SessionWindow::new().map_err(|e| e.to_string())?;
        ui.set_brand_image(crate::icon());
        ui.set_device_name(name.into());
        ui.set_surface(cfg!(target_arch = "aarch64") || native::has_integrated_touch());
        ui.set_view_only(view_only);
        // One catalog for every surface (services/signal/desktop/quality-tiers.json); a stored
        // value from a retired tier maps onto its replacement instead of failing the connection.
        let catalog = crate::quality_catalog();
        let tiers: Vec<String> = catalog["tiers"]
            .as_array()
            .ok_or("画质清单无效")?
            .iter()
            .filter_map(|t| t["value"].as_str().map(str::to_owned))
            .collect();
        let labels: Vec<slint::SharedString> = catalog["tiers"]
            .as_array()
            .ok_or("画质清单无效")?
            .iter()
            .filter_map(|t| t["label"].as_str().map(slint::SharedString::from))
            .collect();
        let wanted = catalog["legacy"][quality.as_str()]
            .as_str()
            .map(str::to_owned)
            .unwrap_or(quality);
        let quality_index = tiers.iter().position(|v| *v == wanted).unwrap_or(0);
        let quality = tiers.get(quality_index).cloned().unwrap_or_else(|| "smooth".into());
        ui.set_quality_labels(slint::ModelRc::new(slint::VecModel::from(labels)));
        ui.set_quality_index(quality_index as i32);
        let audio_enabled = !fixture || info["fixtureAudio"] == true;
        ui.set_audio(audio_enabled);
        let high_res_timer = native::HighResTimer::new();
        info["matchDisplay"] = (!fixture && !view_only).into();
        let (display_tx, display_rx) = mpsc::channel();
        let mut display_tx = Some(display_tx);
        let manager = Manager::start(admission, info, quality, view_only, audio_enabled, diagnostics.clone(), display_rx);
        let shared = manager.shared.clone();
        let tx = manager.tx.clone();
        let input = Rc::new(RefCell::new(Input {
            size: (0, 0),
            mouse: (0., 0.),
            cursor: (0, 0, false),
            cursor_id: 0,
            images: BTreeMap::new(),
            fifo: VecDeque::new(),
            scroll: (0., 0.),
            moves: Moves::default(),
            buttons: [None; 5],
            mouse_in_video: false,
            touch_supported: false,
            keyboard: TouchKeyboard::default(),
            touches: TouchTracker::default(),
            touch_routes: BTreeMap::new(),
            fallback_touch: None,
            pending_touch_payload: None,
            last_touch_move_sent: None,
        }));
        let closed = Rc::new(Cell::new(false));
        let closed_signal = Arc::new(AtomicBool::new(false));
        let clip_sync = if !fixture && !view_only {
            Some(Rc::new(RefCell::new(crate::clipboard::ClipboardSync::start(
                ui.get_clipboard(),
                tx.clone(),
            ))))
        } else {
            None
        };
        let cancel_hook: Rc<RefCell<Option<native::PointerCancelHook>>> = Rc::new(RefCell::new(None));
        let cancel_flags: Rc<RefCell<Option<Arc<AtomicU8>>>> = Rc::new(RefCell::new(None));
        let touch_queue: native::NativeTouchQueue = Arc::new(Mutex::new(VecDeque::new()));
        let touch_hwnd: Rc<Cell<isize>> = Rc::new(Cell::new(0));
        let traffic = Rc::new(RefCell::new(DailyTrafficTracker::new(traffic_usage_path())));
        let render_in_flight = Arc::new(AtomicBool::new(false));
        let upload_epoch = Instant::now();
        let last_upload_us = Arc::new(AtomicU64::new(0));
        let touch_move_timer = Rc::new(Timer::default());
        let retry = Rc::new(RefCell::new(sessioninfo::Reconnect::new()));
        let command_retry = retry.clone();
        let command_tiers = tiers.clone();
        let info = Rc::new(RefCell::new(InfoPanel::new()));
        let info_command = info.clone();
        let weak = ui.as_weak();
        let command_tx = tx.clone();
        let command_closed = closed.clone();
        let command_closed_signal = closed_signal.clone();
        let command_clip_sync = clip_sync.clone();
        let command_logger = logger.clone();
        let command_shared = shared.clone();
        let command_input = input.clone();
        let command_render_in_flight = render_in_flight.clone();
        let command_touch_move_timer = touch_move_timer.clone();
        let command_traffic = traffic.clone();
        let command_target_monitor = target_monitor.clone();
        ui.on_command(move |command| {
            let u = weak.unwrap();
            let close_editor = || {
                if u.get_text_open() {
                    u.set_text_open(false);
                    sync_keyboard(&u, &command_tx);
                }
            };
            match command.as_str() {
                "drag-window" => {
                    native::start_window_drag(&u);
                }
                "toggle-maximize" => {
                    let hwnd = native::hwnd(&u);
                    let was_fs = u.window().with_winit_window(|w| w.fullscreen().is_some()).unwrap_or(false);
                    if was_fs {
                        u.window().with_winit_window(|w| {
                            w.set_fullscreen(None);
                            w.set_maximized(true);
                        });
                        u.set_is_fullscreen(false);
                        u.set_is_maximized(true);
                        u.set_hud_visible(false);
                        u.set_quality_open(false);
                        native::sync_custom_frame(hwnd, false);
                    } else {
                        let next_max = u.window().with_winit_window(|w| {
                            let m = !w.is_maximized();
                            w.set_maximized(m);
                            m
                        }).unwrap_or(false);
                        u.set_is_maximized(next_max);
                        native::sync_custom_frame(hwnd, false);
                    }
                }
                "toggle-fullscreen" => {
                    let hwnd = native::hwnd(&u);
                    let was_fs = u.window().with_winit_window(|w| w.fullscreen().is_some()).unwrap_or(false);
                    if was_fs {
                        u.window().with_winit_window(|w| {
                            w.set_fullscreen(None);
                            w.set_maximized(true);
                        });
                        u.set_is_fullscreen(false);
                        u.set_is_maximized(true);
                        native::sync_custom_frame(hwnd, false);
                    } else {
                        let target = command_target_monitor.clone();
                        u.window().with_winit_window(|w| {
                            w.set_fullscreen(Some(winit::window::Fullscreen::Borderless(
                                target.or_else(|| w.current_monitor()),
                            )));
                        });
                        u.set_is_fullscreen(true);
                        u.set_is_maximized(false);
                        u.set_hud_visible(false);
                        u.set_quality_open(false);
                        u.set_more_open(false);
                        close_editor();
                        native::sync_custom_frame(hwnd, true);
                    }
                }
                "pointer" => {
                    if u.get_remote_shape() {
                        send(&command_tx, Command::Wire(viewer::wire(12, &[])), &u);
                    }
                    u.set_cursor_visible(false);
                    u.set_hide_local_cursor(false);
                    sync_system_cursor(&u, &command_input.borrow());
                }
                "touch-keyboard" => {
                    u.set_hud_visible(false);
                    u.set_more_open(false);
                    u.set_quality_open(false);
                    close_editor();
                    command_input.borrow_mut().keyboard.show_request = true;
                    command_input.borrow_mut().keyboard.show(&u);
                }
                "hide-hud" => {
                    u.set_hud_visible(false);
                    u.set_more_open(false);
                    u.set_quality_open(false);
                    close_editor();
                    u.set_keyboard_error("".into());
                    command_input.borrow_mut().keyboard.close(&u, true);
                    u.window().with_winit_window(|w| w.set_ime_allowed(false));
                    native::set_ime_enabled(native::hwnd(&u), false);
                }
                "minimize" => {
                    command_render_in_flight.store(false, Ordering::Release);
                    command_touch_move_timer.stop();
                    deactivate_input(&command_tx, &u, &mut command_input.borrow_mut());
                    command_input.borrow_mut().keyboard.close(&u, true);
                    u.set_more_open(false);
                    u.set_quality_open(false);
                    u.set_hud_visible(false);
                    u.set_text_open(false);
                    native::set_ime_enabled(native::hwnd(&u), false);
                    u.window().set_minimized(true);
                }
                "capture" => {
                    command_touch_move_timer.stop();
                    u.set_keyboard_error("".into());
                    let mut ci = command_input.borrow_mut();
                    ci.keyboard.close(&u, true);
                    release_all_input(&command_tx, &u, &mut ci);
                    drop(ci);
                    native::set_ime_enabled(native::hwnd(&u), u.get_text_open());
                    sync_keyboard(&u, &command_tx);
                }
                "quality" => {
                    command_touch_move_timer.stop();
                    u.set_captured(false);
                    release_all_input(&command_tx, &u, &mut command_input.borrow_mut());
                    sync_keyboard(&u, &command_tx);
                    u.set_quality_pending(true);
                    u.set_quality_error("".into());
                    send(
                        &command_tx,
                        Command::Quality(
                            command_tiers
                                .get(u.get_quality_index() as usize)
                                .cloned()
                                .unwrap_or_else(|| "smooth".into()),
                        ),
                        &u,
                    );
                }
                "reconnect" => {
                    disconnect_input(&command_tx, &u, &mut command_input.borrow_mut());
                    command_retry.borrow_mut().manual(Instant::now());
                    u.set_failed(false);
                    u.set_retry_text("正在重新连接…".into());
                    u.set_status("正在重新连接…".into());
                    u.set_idle(false);
                    send(&command_tx, Command::Reconnect, &u);
                }
                "audio" => send(&command_tx, Command::Audio(u.get_audio()), &u),
                "clipboard" => {
                    let enabled = u.get_clipboard();
                    send(&command_tx, Command::Clipboard(enabled, None), &u);
                    if let Some(ref sync) = command_clip_sync {
                        sync.borrow().set_enabled(enabled);
                        if enabled {
                            sync.borrow().flush_before_paste();
                        }
                    }
                }
                "text" => {
                    send(&command_tx, Command::Text(u.get_message_text().to_string()), &u);
                    u.set_message_text("".into());
                }
                "status" => {
                    let open=info_command.borrow_mut().toggle_status();
                    u.set_status_open(open);
                }
                "diagnostics" => {
                    let text = diagnostic_report(
                        &command_shared,
                        &u,
                        command_retry.borrow().attempt(),
                    );
                    if let Err(e) = clipboard_win::set_clipboard_string(&text) {
                        u.set_status(format!("复制诊断失败：{e}").into());
                    } else if !view_only && u.get_clipboard() {
                        let clamped = clamp_clipboard(&text);
                        if let Some(ref sync) = command_clip_sync {
                            sync.borrow().mark_known(clamped.clone());
                        }
                        send(
                            &command_tx,
                            Command::Clipboard(true, Some(clamped)),
                            &u,
                        );
                        u.set_status("诊断已复制并同步到远端剪贴板".into());
                    } else {
                        u.set_status("诊断已复制到剪贴板".into());
                    }
                }
                "upload-diagnostics" => {
                    u.set_status("正在上传诊断日志…".into());
                    let diag = command_diagnostics.clone();
                    let bridge = command_bridge.clone();
                    let weak_ui = u.as_weak();
                    std::thread::spawn(move || {
                        let result = diag.flush().and_then(|_| bridge.call(&serde_json::json!({"action":"upload-diagnostics"})));
                        let status = match result {
                            Ok(reply) => if reply["ok"].as_bool() == Some(true) {
                                match reply["uploaded"].as_u64() {
                                    Some(count) => format!("已上传 {count} 条日志"),
                                    None => "已上传部分/失败: 服务响应缺少 uploaded 数量".into(),
                                }
                            } else {
                                format!("已上传部分/失败: {}", reply["error"].as_str().unwrap_or("服务未确认上传成功"))
                            },
                            Err(error) => format!("上传诊断日志失败：{error}"),
                        };
                        let _ = slint::invoke_from_event_loop(move || {
                            if let Some(u) = weak_ui.upgrade() {
                                u.set_status(status.into());
                            }
                        });
                    });
                }
                "disconnect" => {
                    command_render_in_flight.store(false, Ordering::Release);
                    command_touch_move_timer.stop();
                    command_input.borrow_mut().keyboard.close(&u, true);
                    queue_viewer_log(&command_logger, "VIEWER_DISCONNECTED", "ended", "unknown", 0, None, None, false, command_retry.borrow().attempt(), "user_disconnect");
                    command_retry.borrow_mut().cancel();
                    disconnect_input(&command_tx, &u, &mut command_input.borrow_mut());
                    command_traffic.borrow_mut().flush();
                    command_shared.update_lifecycle(
                        4,
                        "会话已结束",
                        "用户断开",
                        command_retry.borrow().attempt(),
                        serde_json::json!({"view_only": u.get_view_only()}),
                    );
                    command_closed.set(true);
                    command_closed_signal.store(true, Ordering::Release);
                    command_shared.clear_frame_wake();
                    if let Some(ref sync) = command_clip_sync {
                        sync.borrow_mut().stop();
                    }
                    u.hide().expect("close session window");
                }
                _ => {
                    u.set_status("未识别的会话操作".into());
                }
            }
        });
        let weak = ui.as_weak();
        let event_tx = tx.clone();
        let event_input = input.clone();
        let info_event = info.clone();
        let move_timer = Timer::default();
        let event_touch_move_timer = touch_move_timer.clone();
        let event_cancel_flags = cancel_flags.clone();
        let event_clip_sync = clip_sync.clone();
        ui.window().on_winit_window_event(move |_, event| {
            let u = weak.unwrap();
            let flags = event_cancel_flags
                .borrow()
                .as_ref()
                .map(|f| f.swap(0, Ordering::AcqRel))
                .unwrap_or(0);
            if flags != 0 {
                let mut i = event_input.borrow_mut();
                handle_cancel_flags(
                    flags,
                    &event_tx,
                    &u,
                    &mut i,
                    Some(&move_timer),
                    &event_touch_move_timer,
                );
            }
            match event {
                winit::event::WindowEvent::Focused(true) => {
                    sync_keyboard(&u, &event_tx);
                    if let Some(ref sync) = event_clip_sync {
                        sync.borrow().flush_before_paste();
                    }
                    let enable_ime = u.get_text_open() || event_input.borrow().keyboard.pane.is_some();
                    native::set_ime_enabled(native::hwnd(&u), enable_ime);
                }
                winit::event::WindowEvent::Focused(false) => {
                    move_timer.stop();
                    event_touch_move_timer.stop();
                    let mut i = event_input.borrow_mut();
                    deactivate_input(&event_tx, &u, &mut i);
                    let preserve_keyboard = i.keyboard.pane.is_some()
                        && TouchKeyboard::preserve_focus_loss(
                            native::is_foreground_window(native::hwnd(&u)),
                            native::is_touch_keyboard_focus_window(),
                        );
                    if !preserve_keyboard {
                        i.keyboard.cancel_pending();
                        i.keyboard.close(&u, true);
                    }
                    i.mouse_in_video = false;
                    u.set_hide_local_cursor(false);
                    sync_system_cursor(&u, &i);
                }
                winit::event::WindowEvent::Ime(winit::event::Ime::Commit(text))
                    if u.get_connected()
                        && !u.get_view_only()
                        && !keyboard::is_full_active(native::hwnd(&u))
                        && !u.get_text_open()
                        && !text.is_empty() =>
                {
                    send(&event_tx, Command::Text(text.clone()), &u);
                    return EventResult::PreventDefault;
                }
                winit::event::WindowEvent::KeyboardInput {
                    event,
                    is_synthetic,
                    ..
                } if !*is_synthetic
                    && u.get_connected()
                    && !u.get_view_only()
                    && !keyboard::is_full_active(native::hwnd(&u))
                    && !u.get_text_open() =>
                {
                    // The touch keyboard can deliver Unicode without a hardware scan code.
                    if matches!(event.physical_key, winit::keyboard::PhysicalKey::Unidentified(_))
                        && let Some(text) = event.text.as_ref().filter(|s| !s.is_empty() && !s.chars().any(char::is_control))
                    {
                        if event.state == winit::event::ElementState::Pressed {
                            send(&event_tx, Command::Text(text.to_string()), &u);
                        }
                        return EventResult::PreventDefault;
                    }
                    if let Some(scan) = event
                        .physical_key
                        .to_scancode()
                        .and_then(keyboard::scancode_from_winit)
                        // Only the low-level hook can prevent the local Start menu.
                        .filter(|&scan| !keyboard::is_win(scan))
                    {
                        let down = event.state == winit::event::ElementState::Pressed;
                        if down && (scan == 0x2F || scan == 0x152) {
                            if let Some(ref sync) = event_clip_sync {
                                sync.borrow().flush_before_paste();
                            }
                        }
                        let payload = keyboard::key_payload(scan, down, event.repeat);
                        send(&event_tx, Command::Wire(viewer::wire(5, &payload)), &u);
                        return EventResult::PreventDefault;
                    }
                }
                winit::event::WindowEvent::CursorLeft { .. } => {
                    let mut i = event_input.borrow_mut();
                    i.moves = Moves::default();
                    i.mouse_in_video = false;
                    u.set_hide_local_cursor(false);
                    sync_system_cursor(&u, &i);
                }
                winit::event::WindowEvent::Resized(_)
                | winit::event::WindowEvent::ScaleFactorChanged { .. } => {
                    move_timer.stop();
                    event_touch_move_timer.stop();
                    let mut i = event_input.borrow_mut();
                    release_all_input(&event_tx, &u, &mut i);
                }
                winit::event::WindowEvent::Touch(touch) => {
                    let scale = u.window().scale_factor() as f64;
                    let (lx, ly) = (touch.location.x / scale, touch.location.y / scale);
                    return process_touch_event(
                        &u,
                        &event_input,
                        &event_tx,
                        &event_touch_move_timer,
                        Some(&move_timer),
                        &info_event,
                        touch.id,
                        touch.phase,
                        lx,
                        ly,
                        false,
                    );
                }
                winit::event::WindowEvent::CursorMoved { position, .. } => {
                    if native::is_touch_synthesized_mouse() {
                        return EventResult::PreventDefault;
                    }
                    {
                        let i = event_input.borrow();
                        if !i.touches.is_empty() || i.fallback_touch.is_some() {
                            return EventResult::Propagate;
                        }
                    }
                    let scale = u.window().scale_factor() as f64;
                    let (mx, my) = (position.x / scale, position.y / scale);
                    let was_hud = u.get_hud_visible();
                    if u.get_is_fullscreen() {
                        // Keep the remote title bar and corner controls reachable.
                        if my <= 4.0 && (mx - u.get_viewport_width() as f64 / 2.).abs() <= 80.0
                            && event_input.borrow().buttons.iter().all(Option::is_none)
                        {
                            u.set_hud_visible(true);
                        } else if my > u.get_bar_height() as f64 + 16.0
                            && u.get_hud_visible() && !u.get_text_open() && !u.get_more_open() && !u.get_quality_open()
                        {
                            u.set_hud_visible(false);
                        }
                    }
                    let mut i = event_input.borrow_mut();
                    let was_in_video = i.mouse_in_video;
                    i.mouse = (mx, my);
                    let pt = point(&u, &i);
                    i.mouse_in_video = pt.is_some();
                    apply_local_cursor(&u, &i, mx, my, pt.is_some(), u.get_view_only());
                    if was_in_video != i.mouse_in_video || was_hud != u.get_hud_visible() {
                        sync_system_cursor(&u, &i);
                    }
                    if let Some(pt) = pt.filter(|_| u.get_connected() && !u.get_view_only()) {
                        for last in i.buttons.iter_mut().flatten() {
                            *last = pt;
                        }
                        match i.moves.queue(Instant::now(), pt) {
                            Some(Duration::ZERO) => {
                                move_timer.stop();
                                send_move(&event_tx, &u, pt);
                            }
                            Some(delay) if !move_timer.running() => {
                                let input = event_input.clone();
                                let tx = event_tx.clone();
                                let window = u.as_weak();
                                move_timer.start(TimerMode::SingleShot, delay, move || {
                                    let Some(u) = window.upgrade() else { return };
                                    let mut i = input.borrow_mut();
                                    if let Some(pt) = i.moves.pending.take() {
                                        if u.get_connected() && !u.get_view_only() && point(&u, &i) == Some(pt) {
                                            i.moves.sent = Some((Instant::now(), pt));
                                            send_move(&tx, &u, pt);
                                        }
                                    }
                                });
                            }
                            _ => {}
                        }
                    } else {
                        i.moves = Moves::default();
                    }
                }
                winit::event::WindowEvent::MouseInput { state, button, .. }
                    if u.get_connected() && !u.get_view_only() =>
                {
                    if native::is_touch_synthesized_mouse() {
                        return EventResult::PreventDefault;
                    }
                    if *state == winit::event::ElementState::Pressed {
                        u.set_keyboard_error("".into());
                    }
                    if *state == winit::event::ElementState::Pressed && u.get_status_open()
                        && !over_toolbar(event_input.borrow().mouse.1, u.get_bar_height())
                    {
                        u.set_status_open(false);
                        info_event.borrow_mut().close_status();
                        return EventResult::Propagate;
                    }
                    let index = match button {
                        winit::event::MouseButton::Left => 0,
                        winit::event::MouseButton::Right => 1,
                        winit::event::MouseButton::Middle => 2,
                        winit::event::MouseButton::Back => 3,
                        winit::event::MouseButton::Forward => 4,
                        _ => return EventResult::Propagate,
                    };
                    let down = *state == winit::event::ElementState::Pressed;
                    let mut i = event_input.borrow_mut();
                    // Always allow physical mouse UP so an active touch can never strand a held button.
                    if down && (!i.touches.is_empty() || i.fallback_touch.is_some()) {
                        return EventResult::Propagate;
                    }
                    let pt = point(&u, &i);
                    i.moves = Moves::default();
                    if let Some((x, y)) = button_point(&mut i.buttons[index], pt, down) {
                        send_mouse_button(&event_tx, &u, (x, y), index as u8, down);
                    }
                }
                winit::event::WindowEvent::MouseWheel { delta, .. }
                    if u.get_connected() && !u.get_view_only() =>
                {
                    if native::is_touch_synthesized_mouse() {
                        return EventResult::PreventDefault;
                    }
                    let pt = {
                        let mut i = event_input.borrow_mut();
                        if !i.touches.is_empty() || i.fallback_touch.is_some() {
                            return EventResult::Propagate;
                        }
                        let pt = point(&u, &i);
                        i.moves = Moves::default();
                        pt
                    };
                    if let Some((x, y)) = pt {
                        let (dx, dy) = match delta {
                            winit::event::MouseScrollDelta::LineDelta(x, y) => {
                                (*x as f64 * 120., *y as f64 * 120.)
                            }
                            winit::event::MouseScrollDelta::PixelDelta(p) => (p.x * 3., p.y * 3.),
                        };
                        let (dx, dy) = if u.get_smooth_wheel() {
                            (dx.round() as i32, dy.round() as i32)
                        } else {
                            let mut i = event_input.borrow_mut();
                            i.scroll.0 += dx;
                            i.scroll.1 += dy;
                            let x = (i.scroll.0 / 120.).trunc() as i32 * 120;
                            let y = (i.scroll.1 / 120.).trunc() as i32 * 120;
                            i.scroll.0 -= x as f64;
                            i.scroll.1 -= y as f64;
                            (x, y)
                        };
                        if dx.abs() <= 12000 && dy.abs() <= 12000 && (dx != 0 || dy != 0) {
                            let mut p = x.to_le_bytes().to_vec();
                            p.extend_from_slice(&y.to_le_bytes());
                            p.extend_from_slice(&dx.to_le_bytes());
                            p.extend_from_slice(&dy.to_le_bytes());
                            send(&event_tx, Command::Wire(viewer::wire(4, &p)), &u);
                        }
                    }
                }
                _ => {}
            }
            EventResult::Propagate
        });
        let weak = ui.as_weak();
        let close_flag = closed.clone();
        let close_signal = closed_signal.clone();
        let close_shared = shared.clone();
        let close_clip_sync = clip_sync.clone();
        let close_render_in_flight = render_in_flight.clone();
        let close_touch_move_timer = touch_move_timer.clone();
        let close_input = input.clone();
        let close_tx = tx.clone();
        let close_logger = logger.clone();
        let close_traffic = traffic.clone();
        ui.window().on_close_requested(move || {
            let u = weak.unwrap();
            close_render_in_flight.store(false, Ordering::Release);
            close_touch_move_timer.stop();
            close_input.borrow_mut().keyboard.close(&u, true);
            queue_viewer_log(&close_logger, "VIEWER_DISCONNECTED", "ended", "unknown", u.get_network_health().max(0), None, None, false, 0, "window_closed");
            disconnect_input(&close_tx, &u, &mut close_input.borrow_mut());
            close_traffic.borrow_mut().flush();
            close_shared.update_lifecycle(
                4,
                "会话已结束",
                "窗口关闭",
                0,
                serde_json::json!({"view_only": u.get_view_only()}),
            );
            close_flag.set(true);
            close_signal.store(true, Ordering::Release);
            close_shared.clear_frame_wake();
            if let Some(ref sync) = close_clip_sync {
                sync.borrow_mut().stop();
            }
            u.hide().expect("hide session");
            slint::CloseRequestResponse::KeepWindowShown
        });
        let uploaded = Arc::new(AtomicU64::new(0));
        let rendered = Arc::new(AtomicU64::new(0));
        let last_rendered_upload = Arc::new(AtomicU64::new(0));
        let render_uploaded = uploaded.clone();
        let render_rendered = rendered.clone();
        let render_last_upload = last_rendered_upload.clone();
        let render_tx = tx.clone();
        let uploaded_peer = Arc::new(AtomicU32::new(0));
        let rendered_peer = uploaded_peer.clone();
        let frame_time = Arc::new(Mutex::new(None::<Instant>));
        let fixture_frames_count = Arc::new(AtomicU64::new(0));
        let upload_ms = Arc::new(Mutex::new(Vec::<f64>::new()));
        let drain_frame = {
            let weak = ui.as_weak();
            let shared = Arc::downgrade(&shared);
            let uploaded = uploaded.clone();
            let uploaded_peer = uploaded_peer.clone();
            let frame_time = frame_time.clone();
            let fixture_frames_count = fixture_frames_count.clone();
            let upload_ms = upload_ms.clone();
            let closed_signal = closed_signal.clone();
            let render_in_flight = render_in_flight.clone();
            let last_upload_us = last_upload_us.clone();
            Arc::new(move || {
                if closed_signal.load(Ordering::Acquire) {
                    return;
                }
                let Some(u) = weak.upgrade() else {
                    return;
                };
                let Some(shared) = shared.upgrade() else {
                    return;
                };
                let now_us = upload_epoch.elapsed().as_micros() as u64;
                let prev_us = last_upload_us.load(Ordering::Acquire);
                if render_in_flight.load(Ordering::Acquire)
                    && prev_us != 0
                    && now_us.saturating_sub(prev_us) < 10_000
                {
                    return;
                }
                shared.clear_frame_wake_pending();
                let frame = shared.frame.lock().expect("frame mutex").take();
                let Some(frame) = frame else {
                    return;
                };
                if frame.generation() != shared.generation() { return; }
                let upload_started = Instant::now();
                uploaded_peer.store(frame.peer(), Ordering::Relaxed);
                match frame.to_slint_image() {
                    Ok((_, _, image)) => {
                        let now = Instant::now();
                        render_in_flight.store(true, Ordering::Release);
                        last_upload_us.store(now_us.max(1), Ordering::Release);
                        u.set_video(image);
                        *frame_time.lock().expect("frame time mutex") = Some(now);
                        uploaded.fetch_add(1, Ordering::Relaxed);
                        let count = fixture_frames_count.fetch_add(1, Ordering::Relaxed) + 1;
                        let elapsed_ms = upload_started.elapsed().as_secs_f64() * 1000.;
                        let mut samples = upload_ms.lock().expect("upload ms mutex");
                        if samples.len() < 1024 {
                            samples.push(elapsed_ms);
                        } else {
                            samples[(count as usize - 1) % 1024] = elapsed_ms;
                        }
                    }
                    Err(e) => u.set_status(e.into()),
                }
            })
        };
        {
            let wake_drain = drain_frame.clone();
            shared.set_frame_wake(move || {
                let wake_drain = wake_drain.clone();
                let _ = slint::invoke_from_event_loop(move || {
                    wake_drain();
                });
            });
        }
        let after_render_in_flight = render_in_flight.clone();
        let after_shared = Arc::downgrade(&shared);
        let after_closed = closed_signal.clone();
        let after_drain = drain_frame.clone();
        ui.window()
            .set_rendering_notifier(move |state, _| {
                if matches!(state, slint::RenderingState::AfterRendering) {
                    after_render_in_flight.store(false, Ordering::Release);
                    let new = render_uploaded.load(Ordering::Relaxed);
                    let old = render_last_upload.swap(new, Ordering::Relaxed);
                    if new > old {
                        render_rendered.fetch_add(1, Ordering::Relaxed);
                        if render_tx.send(Command::Presented(rendered_peer.load(Ordering::Relaxed))).is_err() {
                            eprintln!("render acknowledgement: session ended");
                        }
                    }
                    if !after_closed.load(Ordering::Acquire)
                        && after_shared.upgrade().is_some_and(|s| s.has_pending_frame())
                    {
                        let wake = after_drain.clone();
                        let _ = slint::invoke_from_event_loop(move || {
                            wake();
                        });
                    }
                }
            })
            .map_err(|e| e.to_string())?;
        show_session(&ui, target_monitor.clone())?;
        let drain_native_touches = {
            let weak = ui.as_weak();
            let input = input.clone();
            let tx = tx.clone();
            let touch_move_timer = touch_move_timer.clone();
            let info = info.clone();
            let queue = touch_queue.clone();
            let closed = closed.clone();
            Rc::new(move || {
                if closed.get() {
                    return;
                }
                let Some(u) = weak.upgrade() else { return };
                loop {
                    let ev = queue.lock().expect("touch queue mutex").pop_front();
                    let Some(ev) = ev else { break };
                    let phase = match ev.phase {
                        native::NativeTouchPhase::Started => winit::event::TouchPhase::Started,
                        native::NativeTouchPhase::Moved => winit::event::TouchPhase::Moved,
                        native::NativeTouchPhase::Ended => winit::event::TouchPhase::Ended,
                        native::NativeTouchPhase::Cancelled => winit::event::TouchPhase::Cancelled,
                    };
                    let scale = if ev.scale > 0.1 { ev.scale } else { u.window().scale_factor() as f64 };
                    let (lx, ly) = (ev.phys_x / scale, ev.phys_y / scale);
                    let _ = process_touch_event(
                        &u,
                        &input,
                        &tx,
                        &touch_move_timer,
                        None,
                        &info,
                        ev.id,
                        phase,
                        lx,
                        ly,
                        true,
                    );
                }
            })
        };
        let touch_wake_pending = Arc::new(AtomicBool::new(false));
        let timer_touch_wake_pending = touch_wake_pending.clone();
        let timer_touch_hwnd = touch_hwnd.clone();
        let timer_drain_touches = drain_native_touches.clone();
        let timer_touch_queue = touch_queue.clone();
        let timer_target_monitor = target_monitor.clone();
        let timer = Timer::default();
        let weak = ui.as_weak();
        let timer_info = info.clone();
        let timer_closed = closed.clone();
        let timer_closed_signal = closed_signal.clone();
        let timer_retry = retry.clone();
        let timer_logger = logger;
        let timer_drain = drain_frame.clone();
        let timer_frame_time = frame_time.clone();
        let timer_fixture_frames = fixture_frames_count.clone();
        let timer_upload_ms = upload_ms.clone();
        let timer_cancel_hook = cancel_hook.clone();
        let timer_cancel_flags = cancel_flags.clone();
        let timer_clip_sync = clip_sync.clone();
        let timer_traffic = traffic.clone();
        let mut phase = Phase::Connecting;
        let mut last_state = None::<u32>;
        let mut last_path = "unknown".to_owned();
        let mut last_ui_path = String::new();
        let mut last_ui_network = String::new();
        let mut last_ui_rtt = String::new();
        let mut last_ui_quality = String::new();
        let mut last_ui_fps = String::new();
        let mut last_ui_bandwidth = String::new();
        let mut last_ui_smoothness = "";
        let mut last_ui_smooth_level = -1i32;
        let mut health = NetworkHealth::default();
        let mut last_fs_synced = true;
        let mut last_duration_sec = u64::MAX;
        let mut last_rtt = None::<f64>;
        let mut last_fps = None::<f64>;
        let mut last_health = 0i32;
        let mut last_ui_health = -1i32;
        let mut idle_fence = sessioninfo::IdleFence::default();
        let mut last_accepted_idle = None::<bool>;
        let mut live_since = None::<Instant>;
        let mut quality_error_until = None;
        let mut next_health_sample = Instant::now() + Duration::from_secs(10);
        let start = Instant::now();
        let mut fixture_sent = false;
        let mut fixture_move_count = 0u64;
        let mut fixture_key_pairs = 0u16;
        let mut fixture_next_key = Duration::from_secs(5);
        timer.start(TimerMode::Repeated, Duration::from_millis(16), move || {
            if timer_closed.get() {
                return;
            }
            let u = weak.unwrap();
            if display_tx.is_some() {
                let result = match session_monitor(&u, timer_target_monitor.as_ref()) {
                    Ok((w, h, dpi)) => native::decorate_session(&u).map(|_| {
                        let hwnd = native::hwnd(&u);
                        let hwnd_key = hwnd.0 as isize;
                        timer_touch_hwnd.set(hwnd_key);
                        let drain_rc: Rc<dyn Fn()> = drain_native_touches.clone();
                        NATIVE_TOUCH_DRAINS.with(|map| {
                            map.borrow_mut().insert(hwnd_key, drain_rc);
                        });
                        let pending_for_wake = timer_touch_wake_pending.clone();
                        let closed_for_wake = timer_closed_signal.clone();
                        let wake: native::NativeTouchWake = Arc::new(move || {
                            if closed_for_wake.load(Ordering::Acquire) {
                                return;
                            }
                            if !pending_for_wake.swap(true, Ordering::AcqRel) {
                                let p = pending_for_wake.clone();
                                let _ = slint::invoke_from_event_loop(move || {
                                    p.store(false, Ordering::Release);
                                    NATIVE_TOUCH_DRAINS.with(|map| {
                                        if let Some(f) = map.borrow().get(&hwnd_key).cloned() {
                                            f();
                                        }
                                    });
                                });
                            }
                        });
                        native::set_ime_enabled(hwnd, u.get_text_open());
                        let hook = native::PointerCancelHook::install_with_custom_frame(
                            hwnd,
                            timer_touch_queue.clone(),
                            Some(wake),
                        );
                        *timer_cancel_flags.borrow_mut() = Some(hook.flags());
                        *timer_cancel_hook.borrow_mut() = Some(hook);
                        (w, h, dpi)
                    }),
                    Err(_) if start.elapsed() < Duration::from_secs(3) => return,
                    Err(error) => Err(error),
                };
                if display_tx.take().unwrap().send(result).is_err() {
                    u.set_status("会话初始化已停止".into());
                    u.set_failed(true);
                    return;
                }
            }
            timer_drain_touches();
            let flags = timer_cancel_flags
                .borrow()
                .as_ref()
                .map(|f| f.swap(0, Ordering::AcqRel))
                .unwrap_or(0);
            if flags != 0 {
                let mut i = input.borrow_mut();
                handle_cancel_flags(flags, &tx, &u, &mut i, None, &touch_move_timer);
            }
            if u.get_captured() && !keyboard::is_full_active(native::hwnd(&u)) {
                u.set_captured(false);
            }
            let now = Instant::now();
            if let Some((tier, error)) = shared.stream.lock().expect("stream mutex").take() {
                if let Some(index) = tiers.iter().position(|value| *value == tier) {
                    u.set_quality_index(index as i32);
                }
                u.set_quality_pending(false);
                quality_error_until = (!error.is_empty()).then(|| now + Duration::from_secs(6));
                u.set_quality_error(error.into());
            }
            if quality_error_until.is_some_and(|until| now >= until) {
                quality_error_until = None;
                u.set_quality_error("".into());
            }
            if let Some((s, error)) = shared.state.lock().expect("state mutex").take() {
                let was_connected = u.get_connected();
                phase = Phase::from_code(s);
                if matches!(s, 3 | 4) {
                    u.set_quality_pending(false);
                }
                if s != 1 {
                    u.set_idle(false);
                    render_in_flight.store(false, Ordering::Release);
                    touch_move_timer.stop();
                    let mut i = input.borrow_mut();
                    disconnect_input(&tx, &u, &mut i);
                    i.touch_supported = false;
                    i.keyboard.close(&u, true);
                    u.set_pointer_kind(0);
                    u.set_cursor_visible(false);
                    u.set_hide_local_cursor(false);
                    sync_system_cursor(&u, &i);
                } else {
                    u.set_connected(true);
                    u.set_keyboard_error("".into());
                    if !was_connected && !u.get_view_only() {
                        send(&tx, Command::Wire(viewer::wire(12, &[])), &u);
                    }
                }
                if phase != Phase::Connected && u.get_status_open() {
                    u.set_status_open(false);
                    timer_info.borrow_mut().close_status();
                }
                u.set_status(if error.is_empty() {
                    match s {
                        0 => "正在连接…",
                        1 => "已连接",
                        2 => "正在恢复连接…",
                        3 => "连接失败",
                        _ => "会话已结束",
                    }
                    .into()
                } else {
                    error.clone().into()
                });
                let mut r = timer_retry.borrow_mut();
                match s {
                    1 => {
                        r.connected(now);
                        u.set_failed(false);
                        u.set_retry_text("".into());
                    }
                    2 => {
                        if !error.is_empty() && !r.pending() {
                            u.set_retry_text(error.clone().into());
                        }
                    }
                    3 => match r.failed(now, &error) {
                        // A session that had been working is rebuilt automatically; only the
                        // small pill shows meanwhile, the picture keeps its last frame.
                        Some(_) => {
                            phase = Phase::Reconnecting;
                            u.set_failed(false);
                        }
                        None => {
                            u.set_failed(true);
                            u.set_retry_text("".into());
                            if r.attempt() >= sessioninfo::RECONNECT_DELAYS_MS.len() {
                                u.set_status(format!("自动重连 {} 次仍未成功（{}）。请检查两端网络后点「重新连接」。", r.attempt(), if error.is_empty() { "连接失败" } else { error.as_str() }).into());
                            }
                        }
                    },
                    4 => {
                        r.cancel();
                        u.set_failed(false);
                    }
                    _ => {}
                }
                drop(r);
                shared.update_lifecycle(
                    s,
                    u.get_status().to_string(),
                    if s == 3 { error.clone() } else { String::new() },
                    timer_retry.borrow().attempt(),
                    serde_json::json!({
                        "view_only": u.get_view_only(),
                        "quality_index": u.get_quality_index(),
                        "input_width": input.borrow().size.0,
                        "input_height": input.borrow().size.1,
                    }),
                );
                if last_state != Some(s) {
                    let (event, reason) = match s {
                        1 => ("VIEWER_CONNECTED", "connected"),
                        2 => ("VIEWER_RECONNECTING", "reconnecting"),
                        3 => ("VIEWER_FAILED", "connection_failed"),
                        4 => ("VIEWER_DISCONNECTED", "remote_ended"),
                        _ => ("VIEWER_CONNECTING", "connecting"),
                    };
                    queue_viewer_log(&timer_logger, event, match phase { Phase::Connecting => "connecting", Phase::Connected => "connected", Phase::Reconnecting => "reconnecting", Phase::Failed => "failed", Phase::Ended => "ended" }, &last_path, last_health, last_rtt, last_fps, false, timer_retry.borrow().attempt(), reason);
                    last_state = Some(s);
                }
                if s == 1 {
                    sync_keyboard(&u, &tx);
                }
            }
            timer_drain();
            let mut fresh_stats = None;
            if shared.stats_dirty.load(Ordering::Acquire) {
                fresh_stats = {
                    let stats = shared.stats.lock().expect("stats mutex");
                    shared.stats_dirty.store(false, Ordering::Release);
                    stats.as_ref().filter(|s| s.generation == shared.generation()).cloned()
                };
                if let Some(stats) = fresh_stats.as_ref() {
                    last_rtt = Some(stats.rtt);
                    last_fps = Some(stats.fps);
                    let today_bytes = timer_traffic.borrow_mut().update(stats.total_bytes);
                    if stats.path != last_ui_path {
                        last_ui_path = stats.path.clone();
                        u.set_path(stats.path.clone().into());
                    }
                    if phase == Phase::Connected && idle_fence.accept(
                        stats.generation, stats.idle_epoch, stats.idle_revision, stats.idle,
                    ) {
                        if last_accepted_idle == Some(true) && !stats.idle {
                            live_since = Some(now);
                        }
                        last_accepted_idle = Some(stats.idle);
                        u.set_idle(stats.idle);
                    }
                    let net_text = network_summary(stats.rtt, stats.fps);
                    if net_text != last_ui_network {
                        last_ui_network = net_text.clone();
                        u.set_network(net_text.into());
                    }
                    let rtt_text = if stats.rtt.is_finite() && stats.rtt >= 0.0 {
                        format!("延迟 {:.0}ms", stats.rtt)
                    } else {
                        "延迟 --".to_owned()
                    };
                    if rtt_text != last_ui_rtt {
                        last_ui_rtt = rtt_text.clone();
                        u.set_telemetry_rtt(rtt_text.into());
                    }
                    let qual_text = if stats.width > 0 && stats.height > 0 {
                        format!("{}×{}", stats.width, stats.height)
                    } else {
                        "--".to_owned()
                    };
                    if qual_text != last_ui_quality {
                        last_ui_quality = qual_text.clone();
                        u.set_telemetry_quality(qual_text.into());
                    }
                    let fps_text = if stats.fps.is_finite() && stats.fps >= 0.0 {
                        format!("{:.0} FPS", stats.fps)
                    } else {
                        "-- FPS".to_owned()
                    };
                    if fps_text != last_ui_fps {
                        last_ui_fps = fps_text.clone();
                        u.set_telemetry_fps(fps_text.into());
                    }
                    let bw_text = format_bandwidth_usage(stats.mbps, stats.total_bytes, today_bytes);
                    if bw_text != last_ui_bandwidth {
                        last_ui_bandwidth = bw_text.clone();
                        u.set_telemetry_bandwidth(bw_text.into());
                    }
                    if stats.relayed && last_path != "relay" {
                        last_path = "relay".to_owned();
                        queue_viewer_log(&timer_logger, "VIEWER_RELAY_READY", match phase { Phase::Connecting => "connecting", Phase::Connected => "connected", Phase::Reconnecting => "reconnecting", Phase::Failed => "failed", Phase::Ended => "ended" }, &last_path, last_health, last_rtt, last_fps, false, timer_retry.borrow().attempt(), "relay_ready");
                    }
                }
            }
            if let Some((is_fs, is_max)) = u.window().with_winit_window(|w| (w.fullscreen().is_some(), w.is_maximized())) {
                if u.get_is_fullscreen() != is_fs {
                    u.set_is_fullscreen(is_fs);
                }
                if u.get_is_maximized() != is_max {
                    u.set_is_maximized(is_max);
                }
                if is_fs != last_fs_synced {
                    last_fs_synced = is_fs;
                    native::sync_custom_frame(native::hwnd(&u), is_fs);
                }
            }
            {
                let mut r = timer_retry.borrow_mut();
                if r.take_due(now) {
                    disconnect_input(&tx, &u, &mut input.borrow_mut());
                    u.set_retry_text(format!("正在重连 · 第 {} 次", r.attempt()).into());
                    u.set_idle(false);
                    send(&tx, Command::Reconnect, &u);
                } else if r.stuck(now) {
                    // The request never produced a state change: count it as a failed attempt.
                    match r.failed(now, "重连无响应") {
                        Some(_) => phase = Phase::Reconnecting,
                        None => {
                            phase = Phase::Failed;
                            u.set_failed(true);
                            u.set_retry_text("".into());
                            u.set_status("自动重连未成功，请检查两端网络后点「重新连接」。".into());
                        }
                    }
                } else if r.seconds_left(now) > 0 {
                    u.set_retry_text(format!("网络中断 · {} 秒后重连（第 {} 次）", r.seconds_left(now), r.attempt()).into());
                }
            }
            let last_frame = *timer_frame_time.lock().expect("frame time mutex");
            // A reconnect request can clear the UI idle flag before the next
            // accepted live snapshot arrives. Keep confirmed idle effective
            // until that snapshot so the pre-idle frame cannot mark a freeze.
            let confirmed_idle = u.get_idle() || last_accepted_idle == Some(true);
            let frozen = !confirmed_idle
                && matches!(phase, Phase::Connected | Phase::Reconnecting)
                && visible_freeze_age(now, last_frame, live_since)
                    .is_some_and(sessioninfo::video_frozen);
            if frozen && phase == Phase::Connected && !u.get_status().contains("恢复中") && !u.get_path().contains("恢复中") {
                u.set_status("视频暂时中断，等待恢复".into());
            } else if !frozen && phase == Phase::Connected && u.get_status() == "视频暂时中断，等待恢复" {
                u.set_status("已连接".into());
            }
            let recovering_picture = last_frame.is_some()
                && matches!(phase, Phase::Connecting | Phase::Reconnecting);
            let reconnect = recovering_picture || sessioninfo::reconnect_visible(phase, frozen) || timer_retry.borrow().pending();
            let (network_health, smooth_label) = health.update(
                u.get_connected(),
                reconnect || phase == Phase::Reconnecting || frozen,
                fresh_stats.as_ref(),
            );
            if network_health != last_ui_smooth_level {
                last_ui_smooth_level = network_health;
                u.set_smoothness_level(network_health);
            }
            if smooth_label != last_ui_smoothness {
                last_ui_smoothness = smooth_label;
                u.set_telemetry_smoothness(smooth_label.into());
            }
            if network_health != last_ui_health {
                last_ui_health = network_health;
                u.set_network_health(network_health);
            }
            let phase_label = match phase { Phase::Connecting => "connecting", Phase::Connected => "connected", Phase::Reconnecting => "reconnecting", Phase::Failed => "failed", Phase::Ended => "ended" };
            if network_health != last_health {
                if network_health == 1 || network_health == 2 {
                    queue_viewer_log(&timer_logger, "ANOMALY_VIEWER_HEALTH", phase_label, &last_path, network_health, last_rtt, last_fps, frozen, timer_retry.borrow().attempt(), if network_health == 2 { "congested_frozen_or_reconnecting" } else { "unstable" });
                } else if last_health == 1 || last_health == 2 {
                    queue_viewer_log(&timer_logger, "RECOVERED_VIEWER_HEALTH", phase_label, &last_path, network_health, last_rtt, last_fps, frozen, timer_retry.borrow().attempt(), "health_recovered");
                }
                last_health = network_health;
            }
            if now >= next_health_sample {
                queue_viewer_log(&timer_logger, "VIEWER_SAMPLE", phase_label, &last_path, network_health, last_rtt, last_fps, frozen, timer_retry.borrow().attempt(), "periodic");
                next_health_sample = now + Duration::from_secs(10);
            }
            if u.get_reconnect_visible() != reconnect {
                u.set_reconnect_visible(reconnect);
            }
            if reconnect {
                u.set_reconnect_angle((u.get_reconnect_angle() + 9.) % 360.);
            }
            let fixture_frames = timer_fixture_frames.load(Ordering::Relaxed);
            if fixture&&u.get_connected()&&fixture_frames>=30&&!fixture_sent{
              let mut p=320i32.to_le_bytes().to_vec();p.extend_from_slice(&180i32.to_le_bytes());send(&tx,Command::Wire(viewer::wire(2,&p)),&u);for down in [1u8,0]{let mut button=p.clone();button.extend_from_slice(&[0,down]);send(&tx,Command::Wire(viewer::wire(3,&button)),&u);}send(&tx,Command::Text("Rust viewer 中文 🧪".into()),&u);send(&tx,Command::Clipboard(true,Some("Rust clipboard fixture".into())),&u);fixture_sent=true;
            }
            if fixture && fixture_sent && u.get_connected() {
                fixture_move_count += 1;
                let mut p=(320i32+(fixture_move_count%400)as i32).to_le_bytes().to_vec();p.extend_from_slice(&180i32.to_le_bytes());
                send(&tx,Command::Wire(viewer::wire(2,&p)),&u);
                if start.elapsed() >= fixture_next_key && start.elapsed().as_secs()+10 < fixture_seconds {
                    let scan=30u16+fixture_key_pairs%40;
                    for down in [1u8,0] { let mut p=scan.to_le_bytes().to_vec();p.extend_from_slice(&[down,0]);send(&tx,Command::Wire(viewer::wire(5,&p)),&u); }
                    fixture_key_pairs+=1;fixture_next_key=start.elapsed()+Duration::from_secs(1);
                }
            }
            if fixture&&start.elapsed().as_secs()>=fixture_seconds{if let Some(report)=&fixture_report{
              let stats=shared.stats.lock().expect("stats mutex").clone();let diagnostics=stats.as_ref().map(|s|s.diagnostics.clone()).unwrap_or_default();let passed=fixture_frames>120&&fixture_sent&&stats.as_ref().is_some_and(|s|s.hardware)&&u.get_connected();
              let mut upload_ms = timer_upload_ms.lock().expect("upload ms mutex").clone();
              upload_ms.sort_by(f64::total_cmp);let percentile=|p:f64|if upload_ms.is_empty(){-1.}else{upload_ms[(p*upload_ms.len()as f64).ceil()as usize-1]};
              let value=serde_json::json!({"passed":passed,"uploaded_frames":fixture_frames,"distinct_render_callbacks":rendered.load(Ordering::Relaxed),"ui_dropped":shared.ui_dropped.load(Ordering::Relaxed),"duration_ms":start.elapsed().as_millis(),"cpu_image_prepare_p50_ms":percentile(0.5),"cpu_image_prepare_p95_ms":percentile(0.95),"diagnostics":diagnostics,"input_fixture":fixture_sent,"pointer_moves_attempted":fixture_move_count,"key_pairs_attempted":fixture_key_pairs,"capture":false});
              let result=std::fs::write(report,serde_json::to_vec_pretty(&value).expect("fixture JSON"));if let Err(e)=result{u.set_status(e.to_string().into());}if let Ok(pixels)=u.window().take_snapshot(){if let Err(e)=crate::save_png(&report.with_file_name("session.png"),pixels){u.set_status(e.into());}}if let Err(e)=native::whole_window(&u,&report.with_file_name("whole-session.png")){u.set_status(e.into());}
            }timer_closed.set(true);timer_closed_signal.store(true, Ordering::Release);u.hide().expect("fixture session ended");return;}
            let elapsed = start.elapsed().as_secs();
            if elapsed != last_duration_sec {
                last_duration_sec = elapsed;
                u.set_duration(format!("{:02}:{:02}", elapsed / 60, elapsed % 60).into());
            }
            let messages = std::mem::take(&mut *shared.wire.lock().expect("wire mutex"));
            for raw in messages {
                let result = {
                    let mut i = input.borrow_mut();
                    cursor(&u, &mut i, &raw)
                };
                if let Err(e) = result { u.set_status(e.into()); }
            }
            {
                let mut i = input.borrow_mut();
                let size = i.size;
                i.keyboard.tick(&u, size);
            }
            if !fixture && !view_only {
                let enabled = u.get_clipboard();
                if enabled {
                    if let Some(text) = shared.clipboard.lock().expect("clipboard mutex").take() {
                        if let Some(ref sync) = timer_clip_sync {
                            sync.borrow().set_remote(text);
                        }
                    }
                }
                if let Some(ref sync) = timer_clip_sync {
                    for msg in sync.borrow().take_errors() {
                        u.set_status(msg.into());
                    }
                }
            }
        });
        Ok(Self {
            ui,
            timer,
            closed,
            closed_signal,
            clip_sync,
            cancel_hook,
            touch_hwnd,
            traffic,
            manager: Some(manager),
            diagnostics,
            _high_res_timer: high_res_timer,
        })
    }
    pub fn flush_diagnostics(&self) -> Result<(), String> {
        self.diagnostics.flush()
    }
    pub fn tick(&mut self) -> bool {
        !self.closed.get()
    }
}
impl Drop for Panel {
    fn drop(&mut self) {
        stop_keyboard(&self.ui);
        self.traffic.borrow_mut().flush();
        self.closed_signal.store(true, Ordering::Release);
        native::set_window_custom_cursor(native::hwnd(&self.ui), None);
        if let Some(clip_sync) = self.clip_sync.take() {
            clip_sync.borrow_mut().stop();
        }
        self.timer.stop();
        self.cancel_hook.borrow_mut().take();
        let hwnd_key = self.touch_hwnd.get();
        if hwnd_key != 0 {
            NATIVE_TOUCH_DRAINS.with(|map| {
                map.borrow_mut().remove(&hwnd_key);
            });
        }
        if let Some(manager) = self.manager.take() {
            if self.ui.get_connected() && !self.ui.get_view_only() {
                send(&manager.tx, Command::Release, &self.ui);
            }
            manager.shared.clear_frame_wake();
            manager.finish();
        }
        if let Err(e) = self.ui.hide() {
            eprintln!("session hide failed: {e}");
        }
    }
}
#[cfg(test)]
mod tests {
    #[test]
    fn idle_to_live_wake_uses_live_since_for_freeze_age() {
        use super::*;
        let wake = Instant::now();
        let pre_idle_frame = wake - Duration::from_secs(60);
        let after_wake = wake + Duration::from_millis(150);

        let age = visible_freeze_age(after_wake, Some(pre_idle_frame), Some(wake))
            .expect("idle-to-live transition supplies a freeze anchor");
        assert_eq!(age, Duration::from_millis(150));
        assert!(!sessioninfo::video_frozen(age));

        let fresh_frame = after_wake;
        let age_after_frame =
            visible_freeze_age(after_wake, Some(fresh_frame), Some(wake)).unwrap();
        assert_eq!(age_after_frame, Duration::ZERO);
        assert!(!sessioninfo::video_frozen(age_after_frame));
    }

    #[test]
    fn surface_keyboard_tracks_taps_without_reopening_on_cursor_updates() {
        use super::*;
        let mut k = TouchKeyboard::default();
        assert!(!k.contact(1, TOUCH_DOWN, 20., 50., true));
        assert!(k.contact(1, TOUCH_UP, 22., 51., false));
        k.on_cursor(10, true);
        assert_eq!(k.editable, None);
        for step in 0..2u64 {
            let baseline = 10 + step;
            k.tap((20, 50));
            let t = k.pending.unwrap();
            // Stale pre-tap sequence feedback must not trigger a keyboard decision.
            k.on_cursor(baseline, true);
            assert_eq!(k.decision(t + Duration::from_millis(200)), None);
            // Post-tap sequence feedback settles the decision once.
            k.on_cursor(baseline + 1, true);
            assert_eq!(k.decision(t + Duration::from_millis(210)), Some(true));
            assert_eq!(k.decision(t + Duration::from_millis(500)), None);
        }
        k.tap((45, 50));
        let t = k.pending.unwrap();
        // Stale editable=true from previously focused text box is ignored under high RTT.
        k.on_cursor(12, true);
        assert_eq!(k.decision(t + Duration::from_millis(200)), None);
        k.on_cursor(13, false);
        assert_eq!(k.decision(t + Duration::from_millis(500)), Some(false));
        k.tap((20, 50));
        k.on_cursor(14, true);
        assert_eq!(k.decision(Instant::now() + Duration::from_secs(4)), None);
    }

    #[test]
    fn floating_touch_keyboard_zero_occlusion_keeps_pane_and_ime_state() {
        use super::*;
        let mut k = TouchKeyboard::default();
        k.opened = Some(Instant::now());
        assert!(!k.update_occlusion(false));
        assert!(!k.dismissed);
        assert!(k.opened.is_some());
    }

    #[test]
    fn touch_keyboard_focus_grace_preserves_transient_activation() {
        use super::*;
        assert!(TouchKeyboard::preserve_focus_loss(true, false));
        assert!(TouchKeyboard::preserve_focus_loss(false, true));
        assert!(!TouchKeyboard::preserve_focus_loss(false, false));
    }

    #[test]
    fn explicit_touch_keyboard_dismissal_blocks_automatic_reopen() {
        use super::*;
        let mut k = TouchKeyboard::default();
        k.visible = true;
        assert!(k.update_occlusion(false));
        assert!(k.dismissed);
        assert_eq!(k.decision(Instant::now()), None);

        k.tap((20, 50));
        let tap = k.pending.expect("deliberate tap starts a pending decision");
        k.on_cursor(k.tap_baseline_seq + 1, true);
        assert_eq!(k.decision(tap + Duration::from_millis(200)), Some(true));
    }

    #[test]
    fn surface_gestures_and_keyboard_bounds() {
        use super::*;
        let mut k = TouchKeyboard::default();
        k.contact(1, TOUCH_DOWN, 10., 20., true);
        k.contact(1, TOUCH_UPDATE, 100., 20., false);
        assert!(!k.contact(1, TOUCH_UP, 10., 20., false));
        k.contact(1, TOUCH_DOWN, 10., 20., true);
        k.contact(2, TOUCH_DOWN, 10., 20., false);
        assert!(!k.contact(1, TOUCH_UP, 10., 20., false));
        assert_eq!(keyboard_lift(250., 500., 800.), 0.);
        assert_eq!(keyboard_lift(600., 500., 800.), 156.);
        assert_eq!(keyboard_lift(799., 500., 800.), 300.);
        assert_eq!(keyboard_lift(799., 800., 800.), 0.);
    }

    #[test]
    fn lifted_viewport_maps_taps_to_exact_remote_coordinates() {
        use super::*;
        // 1920x1080 remote video in 1920x1080 window lifted up by 156px (viewport_y = -156).
        assert_eq!(
            map_point_strict(0., -156., 1920., 1080., (1920, 1080), 400., 444.),
            Some((400, 600))
        );
        // Clamped coordinate preserves horizontal/vertical bounds while lifted.
        assert_eq!(
            map_point_clamped(0., -156., 1920., 1080., (1920, 1080), 400., 444.),
            Some((400, 600))
        );
        // Letterboxed 1920x1080 in 1920x1200 (oy = 60) lifted by 200px.
        assert_eq!(
            map_point_strict(0., -200., 1920., 1200., (1920, 1080), 100., 360.),
            Some((100, 500))
        );
    }

    #[test]
    fn only_remote_presses_get_remote_releases() {
        let mut held = None;
        let pt = Some((12, 45));
        assert_eq!(super::button_point(&mut held, None, true), None);
        assert_eq!(super::button_point(&mut held, pt, false), None);
        assert_eq!(super::button_point(&mut held, pt, true), pt);
        assert_eq!(super::button_point(&mut held, None, false), pt);
        assert_eq!(super::button_point(&mut held, pt, false), None);
    }

    #[test]
    fn hud_handle_bounds_block_remote_click_only_when_collapsed() {
        assert!(super::over_hud_handle(960., 0., 1920., 0.));
        assert!(super::over_hud_handle(912.1, 23.9, 1920., 0.));
        assert!(super::over_hud_handle(1007.9, 12., 1920., 0.));
        assert!(!super::over_hud_handle(912., 12., 1920., 0.));
        assert!(!super::over_hud_handle(1008., 12., 1920., 0.));
        assert!(!super::over_hud_handle(960., 24., 1920., 0.));
        assert!(!super::over_hud_handle(911.9, 10., 1920., 0.));
        assert!(!super::over_hud_handle(1008.1, 10., 1920., 0.));
        assert!(!super::over_hud_handle(960., 10., 1920., 40.));
    }

    #[test]
    fn touch_tracker_encodes_exact_wire_format_and_lifecycle() {
        let size = (1920, 1080);
        let mut tracker = super::TouchTracker::default();
        let down = tracker.update(42, super::TOUCH_DOWN, 100, 200, size).unwrap();
        assert_eq!(down.len(), 1 + 12);
        assert_eq!(down[0], 1);
        assert_eq!(u16::from_le_bytes([down[1], down[2]]), 1);
        assert_eq!(down[3], super::TOUCH_DOWN);
        assert_eq!(down[4], 0);
        assert_eq!(i32::from_le_bytes([down[5], down[6], down[7], down[8]]), 100);
        assert_eq!(i32::from_le_bytes([down[9], down[10], down[11], down[12]]), 200);

        // Identical move is deduplicated.
        assert!(tracker.update(42, super::TOUCH_UPDATE, 100, 200, size).is_none());

        // Second contact clamps to remote display bounds and includes first contact as Update.
        let down2 = tracker.update(99, super::TOUCH_DOWN, 9999, -50, size).unwrap();
        assert_eq!(down2.len(), 1 + 24);
        assert_eq!(down2[0], 2);
        assert_eq!(down2[3], super::TOUCH_UPDATE);
        assert_eq!(down2[15], super::TOUCH_DOWN);
        assert_eq!(i32::from_le_bytes([down2[17], down2[18], down2[19], down2[20]]), 1919);
        assert_eq!(i32::from_le_bytes([down2[21], down2[22], down2[23], down2[24]]), 0);

        // Up emits final contact then drops it.
        let up = tracker.update(42, super::TOUCH_UP, 120, 240, size).unwrap();
        assert_eq!(up[0], 2);
        assert_eq!(up[3], super::TOUCH_UP);
        assert_eq!(up[15], super::TOUCH_UPDATE);

        // Cancel remaining active contact.
        let cancel = tracker.cancel_all().unwrap();
        assert_eq!(cancel.len(), 1 + 12);
        assert_eq!(cancel[3], super::TOUCH_CANCEL);
        assert!(tracker.cancel_all().is_none());
        assert!(tracker.is_empty());

        // Enforces 10-contact maximum.
        for id in 1..=10u64 {
            assert!(tracker.update(id, super::TOUCH_DOWN, id as i32, id as i32, size).is_some());
        }
        assert!(tracker.update(11, super::TOUCH_DOWN, 50, 50, size).is_none());
        assert_eq!(tracker.cancel_all().unwrap()[0], 10);
    }

    #[test]
    fn toolbar_edges_exclude_remote_input() {
        for height in [0., 40., 84., 120., 164.] {
            assert!(super::over_toolbar(height as f64 - 0.1, height));
            assert!(!super::over_toolbar(height as f64, height));
        }
    }

    #[test]
    fn movement_keeps_latest_point_and_original_deadline() {
        use super::{Duration, Instant, Moves};
        let mut moves = Moves::default();
        let now = Instant::now();
        let ms = Duration::from_millis;
        assert_eq!(moves.queue(now, (1, 1)), Some(ms(0)));
        assert_eq!(moves.queue(now + ms(1), (2, 2)), Some(ms(7)));
        assert_eq!(moves.queue(now + ms(6), (3, 3)), Some(ms(2)));
        assert_eq!(moves.pending, Some((3, 3)));
        assert_eq!(moves.queue(now + ms(7), (1, 1)), None);
        assert_eq!(moves.pending, None);
        assert_eq!(moves.queue(now + ms(8), (4, 4)), Some(ms(0)));
    }

    #[test]
    fn fullscreen_preserves_desktop_edges_and_aspect() {
        use super::compute_geometry;
        for (width, height) in [(1920., 1080.), (2560., 1440.), (1280., 720.)] {
            let (x, y, sx, sy) = compute_geometry(width, height, (1920, 1080)).unwrap();
            assert_eq!((x, y), (0., 0.));
            assert_eq!(sx, sy);
            assert_eq!((width / sx, height / sy), (1920., 1080.));
        }
        assert_eq!(compute_geometry(1920., 1080., (1728, 1080)), Some((96., 0., 1., 1.)));
        assert_eq!(compute_geometry(1920., 1200., (1920, 1080)), Some((0., 60., 1., 1.)));
        assert!(compute_geometry(0., 1080., (1728, 1080)).is_none());
        assert!(compute_geometry(1920., 1080., (0, 1080)).is_none());
    }

    #[test]
    #[ignore = "opens a native fullscreen window on the Windows desktop"]
    fn native_fullscreen_matches_monitor() {
        use super::*;
        use winit::platform::windows::EventLoopBuilderExtWindows;
        let mut builder = winit::event_loop::EventLoop::with_user_event();
        builder.with_any_thread(true);
        slint::BackendSelector::new()
            .backend_name("winit".into())
            .renderer_name("femtovg-wgpu".into())
            .with_winit_event_loop_builder(builder)
            .select().unwrap();
        let ui = SessionWindow::new().unwrap();
        show_session(&ui, None).unwrap();
        let window = ui.as_weak();
        Timer::single_shot(Duration::from_millis(600), move || {
            let u = window.unwrap();
            let detected = session_monitor(&u, None).unwrap();
            u.window().with_winit_window(|w| {
                let monitor = w.current_monitor().unwrap();
                println!("client {:?}, monitor {:?}", w.inner_size(), monitor.size());
                assert!(w.fullscreen().is_some());
                assert_eq!(w.inner_size(), monitor.size());
                let expected_dpi = (monitor.scale_factor() * 100.0).round().clamp(100.0, 500.0) as u32;
                assert_eq!(detected, (monitor.size().width, monitor.size().height, expected_dpi));
                assert_eq!(w.inner_position().unwrap(), monitor.position());
            }).unwrap();
            assert_eq!(u.get_bar_height(), 0.);
            assert_eq!(u.get_viewport_y(), 0.);
            u.hide().unwrap();
            slint::quit_event_loop().unwrap();
        });
        slint::run_event_loop().unwrap();
    }

    #[test]
    fn network_summary_reports_only_measured_values() {
        assert_eq!(super::network_summary(24.4, 59.6), "RTT 24ms · 60 FPS");
        assert_eq!(super::network_summary(-1.0, 0.0), "RTT 未测量 · 0 FPS");
        assert_eq!(super::network_summary(f64::NAN, f64::INFINITY), "RTT 未测量 · FPS 未测量");
    }

    #[test]
    fn hook_requires_focused_remote_control_and_no_local_editor() {
        use super::{keyboard::Mode, keyboard_mode};
        assert_eq!(keyboard_mode(true, true, false, false, false), Mode::WinOnly);
        assert_eq!(keyboard_mode(true, true, false, false, true), Mode::Full);
        for captured in [false, true] {
            assert_eq!(keyboard_mode(false, true, false, false, captured), Mode::Off);
            assert_eq!(keyboard_mode(true, false, false, false, captured), Mode::Off);
            assert_eq!(keyboard_mode(true, true, true, false, captured), Mode::Off);
            assert_eq!(keyboard_mode(true, true, false, true, captured), Mode::Off);
        }
    }

    #[test]
    fn stable_85ms_desktop_stays_healthy_across_variable_fps_and_refresh_bursts() {
        use super::{NetworkHealth, viewer::Stats};
        let mut health = NetworkHealth::default();
        for (fps, mbps) in [(60., 4.2), (24., 2.5), (10., 2.), (4., 1.2), (2., 0.1), (0., 0.), (30., 5.)] {
            let stats = Stats { rtt: 85., fps, mbps, loss_percent: 0.5, ..Stats::default() };
            assert_eq!(health.update(true, false, Some(&stats)), (0, "流畅"));
        }
    }

    #[test]
    fn health_requires_two_bad_samples_and_three_good_ones() {
        use super::{NetworkHealth, viewer::Stats};
        let mut health = NetworkHealth::default();
        let bad = Stats { rtt: 125., ..Stats::default() };
        let good = Stats { rtt: 85., ..Stats::default() };
        assert_eq!(health.update(true, false, Some(&bad)).0, 0);
        for _ in 0..60 {
            assert_eq!(health.update(true, false, None).0, 0);
        }
        assert_eq!(health.update(true, false, Some(&good)).0, 0);
        assert_eq!(health.update(true, false, Some(&bad)).0, 0);
        assert_eq!(health.update(true, false, Some(&bad)), (1, "一般"));
        for sample in [&good, &good, &bad, &good, &good] {
            assert_eq!(health.update(true, false, Some(sample)).0, 1);
            assert_eq!(health.update(true, false, None).0, 1);
        }
        assert_eq!(health.update(true, false, Some(&good)), (0, "流畅"));
    }

    #[test]
    fn health_thresholds_handle_loss_drops_and_generation_changes() {
        use super::{NetworkHealth, viewer::Stats};
        let mut health = NetworkHealth::default();
        let mut stats = Stats { rtt: 85., loss_percent: 3., ..Stats::default() };
        assert_eq!(health.update(true, false, Some(&stats)).0, 0);
        stats.loss_percent = 15.;
        assert_eq!(health.update(true, false, Some(&stats)).0, 1);
        stats.loss_percent = 0.;
        stats.rtt = 200.;
        assert_eq!(health.update(true, false, Some(&stats)).0, 2);
        stats.rtt = 85.;
        for dropped in [3, 6, 9] {
            stats.dropped = dropped;
            health.update(true, false, Some(&stats));
        }
        assert_eq!(health.update(true, false, None).0, 1);
        stats.dropped += 8;
        assert_eq!(health.update(true, false, Some(&stats)).0, 1);
        stats.generation += 1;
        stats.dropped += 8;
        assert_eq!(health.update(true, false, Some(&stats)).0, 1);
        stats.dropped += 8;
        assert_eq!(health.update(true, false, Some(&stats)).0, 1);
        stats.dropped += 8;
        assert_eq!(health.update(true, false, Some(&stats)).0, 2);
    }

    #[test]
    fn freeze_is_immediate_but_recovery_needs_fresh_samples() {
        use super::{NetworkHealth, viewer::Stats};
        let mut health = NetworkHealth::default();
        let good = Stats { rtt: 85., ..Stats::default() };
        assert_eq!(health.update(false, false, None), (1, "连接中"));
        assert_eq!(health.update(true, true, None), (2, "卡顿"));
        for expected in [2, 2, 0] {
            assert_eq!(health.update(true, false, Some(&good)).0, expected);
        }
        assert_eq!(health.update(false, true, None), (2, "卡顿"));
        assert_eq!(health.update(false, false, None), (1, "连接中"));
        assert_eq!(health.update(true, false, Some(&good)), (0, "流畅"));
    }

    #[test]
    fn bandwidth_formatting_and_daily_persistence() {
        assert_eq!(
            super::format_bandwidth_usage(0.4, 512 * 1024, 15 * 1024 * 1024),
            "50 KB/s · 本次 512 KB / 今日 15.0 MB"
        );
        assert_eq!(
            super::format_bandwidth_usage(4.26, 494 * 1024 * 1024, 3 * 1024 * 1024 * 1024),
            "4.3 Mbps · 本次 494 MB / 今日 3.00 GB"
        );
        let dir = std::env::temp_dir().join(format!("velodesk-traffic-test-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        let path = dir.join("traffic-usage.json");
        {
            let mut t = super::DailyTrafficTracker::new(path.clone());
            assert_eq!(t.update(1024), 1024);
            assert_eq!(t.update(4096), 4096);
            t.flush();
        }
        {
            let mut t2 = super::DailyTrafficTracker::new(path.clone());
            assert_eq!(t2.update(2048), 6144);
            t2.flush();
        }
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn input_wire_layout() {
        let b = super::viewer::wire(5, &[0x5b, 1, 1, 0]);
        assert_eq!(&b[0..4], &[0x52, 0x44, 0x50, 0x31]);
        assert_eq!(b.len(), 28);
        assert_eq!(b[5], 5);
        assert_eq!(b[6], 4);
    }

    #[test]
    fn pointer_kind_preserves_shapes_and_hides_when_invisible() {
        for shape in 0u8..=12 {
            assert_eq!(super::pointer_kind_from_cursor(shape, true), shape as i32);
            assert_eq!(super::pointer_kind_from_cursor(shape, false), -1);
        }
        assert_eq!(super::pointer_kind_from_cursor(255, true), 255);
        assert_eq!(super::pointer_kind_from_cursor(255, false), -1);
    }

    #[test]
    fn winit_cursor_maps_all_standard_shapes() {
        use super::winit::window::CursorIcon;
        let cases = [
            (-1, None),
            (-99, None),
            (0, Some(CursorIcon::Default)),
            (1, Some(CursorIcon::Text)),
            (2, Some(CursorIcon::Pointer)),
            (3, Some(CursorIcon::Crosshair)),
            (4, Some(CursorIcon::EwResize)),
            (5, Some(CursorIcon::NsResize)),
            (6, Some(CursorIcon::NwseResize)),
            (7, Some(CursorIcon::NeswResize)),
            (8, Some(CursorIcon::Move)),
            (9, Some(CursorIcon::Wait)),
            (10, Some(CursorIcon::Progress)),
            (11, Some(CursorIcon::NotAllowed)),
            (12, Some(CursorIcon::Help)),
            (13, Some(CursorIcon::Default)),
            (14, Some(CursorIcon::ContextMenu)),
            (15, Some(CursorIcon::VerticalText)),
            (21, Some(CursorIcon::EResize)),
            (29, Some(CursorIcon::ColResize)),
            (31, Some(CursorIcon::AllScroll)),
            (34, Some(CursorIcon::NsResize)),
            (44, Some(CursorIcon::SwResize)),
            (255, Some(CursorIcon::Default)),
        ];
        for (kind, expected) in cases {
            assert_eq!(super::winit_cursor_for_pointer_kind(kind), expected, "kind={kind}");
        }
    }

    #[test]
    fn custom_cursor_routing_uses_native_path_and_clears_for_standard_shapes() {
        assert!(super::cursor_uses_native_custom(13, true));
        assert!(!super::cursor_uses_native_custom(0, true));
        assert!(super::cursor_uses_native_custom(255, true));
        assert!(!super::cursor_uses_native_custom(1, true));
        assert!(!super::cursor_uses_native_custom(12, true));
        assert!(!super::cursor_uses_native_custom(31, true));
        assert!(!super::cursor_uses_native_custom(44, true));
        assert!(!super::cursor_uses_native_custom(13, false));
    }

    #[test]
    fn clamp_clipboard_strips_nul_and_truncates_utf16() {
        let clean = super::clamp_clipboard("hello\0world");
        assert_eq!(clean, "helloworld");

        let huge = format!("HEAD_{}_TAIL🧪", "a".repeat(40_000));
        let clamped = super::clamp_clipboard(&huge);
        assert!(clamped.encode_utf16().count() <= 32768);
        assert!(clamped.starts_with("HEAD_"));
        assert!(clamped.contains("...[已截断]..."));
        assert!(clamped.ends_with("_TAIL🧪"));
    }
}

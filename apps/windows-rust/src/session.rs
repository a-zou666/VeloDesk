use crate::{
    SessionWindow,
    bridge::Bridge,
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
        atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering},
        mpsc::{self, SyncSender},
    },
    time::{Duration, Instant},
};
use winit::platform::scancode::PhysicalKeyExtScancode;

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

pub struct Panel {
    ui: SessionWindow,
    timer: Timer,
    closed: Rc<Cell<bool>>,
    closed_signal: Arc<AtomicBool>,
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

struct Input {
    size: (u32, u32),
    mouse: (f64, f64),
    cursor: (i32, i32, bool),
    cursor_id: u32,
    images: BTreeMap<u32, Cursor>,
    fifo: VecDeque<u32>,
    last_clipboard: String,
    scroll: (f64, f64),
    moves: Moves,
    buttons: [Option<(i32, i32)>; 5],
    mouse_in_video: bool,
}
struct Cursor {
    w: u32,
    h: u32,
    hot: (u32, u32),
    scale: u32,
    parts: Vec<Option<Vec<u8>>>,
    image: Option<slint::Image>,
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

fn session_monitor(ui: &SessionWindow) -> Result<winit::dpi::PhysicalSize<u32>, String> {
    ui.window()
        .with_winit_window(|w| w.current_monitor().map(|m| m.size()))
        .flatten()
        .ok_or_else(|| "无法读取全屏窗口所在显示器的分辨率".to_string())
}

fn show_session(ui: &SessionWindow) -> Result<(), String> {
    ui.window().set_fullscreen(true);
    ui.show().map_err(|e| e.to_string())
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

fn point(ui: &SessionWindow, input: &Input) -> Option<(i32, i32)> {
    let size = input.size;
    let (ox, oy, sx, sy) = geometry(ui, size)?;
    let (x, y) = input.mouse;
    if over_toolbar(y, ui.get_bar_height()) {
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
        _ => Some(CursorIcon::Default),
    }
}
fn sync_system_cursor(ui: &SessionWindow, input: &Input) {
    if ui.get_view_only() || ui.get_remote_shape() {
        return;
    }
    let active = ui.get_connected()
        && input.mouse_in_video
        && !over_toolbar(input.mouse.1, ui.get_bar_height())
        && !ui.get_hud_visible()
        && !ui.get_more_open()
        && !ui.get_text_open();
    let kind = ui.get_pointer_kind();
    ui.window().with_winit_window(|w| {
        if active {
            match winit_cursor_for_pointer_kind(kind) {
                Some(icon) => {
                    w.set_cursor_visible(true);
                    w.set_cursor(icon);
                }
                None => {
                    w.set_cursor_visible(false);
                }
            }
        } else {
            w.set_cursor_visible(true);
            w.set_cursor(winit::window::CursorIcon::Default);
        }
    });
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
            return Ok(());
        }
        7 if p.len() == 20 => {
            let visible = p[17] != 0;
            ui.set_pointer_kind(pointer_kind_from_cursor(p[16], visible));
            input.cursor = (get(p, 8, 4) as i32, get(p, 12, 4) as i32, visible);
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
        bridge: Bridge,
        mut info: Value,
        name: String,
        quality: String,
        view_only: bool,
    ) -> Result<Self, String> {
        let fixture = info["fixture"].as_bool() == Some(true);
        info["handle"].as_str().ok_or("会话缺少 handle")?;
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
        let manager = Manager::start(bridge.clone(), info, quality, view_only, audio_enabled, diagnostics.clone(), display_rx);
        let shared = manager.shared.clone();
        let tx = manager.tx.clone();
        let input = Rc::new(RefCell::new(Input {
            size: (0, 0),
            mouse: (0., 0.),
            cursor: (0, 0, false),
            cursor_id: 0,
            images: BTreeMap::new(),
            fifo: VecDeque::new(),
            last_clipboard: String::new(),
            scroll: (0., 0.),
            moves: Moves::default(),
            buttons: [None; 5],
            mouse_in_video: false,
        }));
        let closed = Rc::new(Cell::new(false));
        let closed_signal = Arc::new(AtomicBool::new(false));
        let retry = Rc::new(RefCell::new(sessioninfo::Reconnect::new()));
        let command_retry = retry.clone();
        let command_tiers = tiers.clone();
        let info = Rc::new(RefCell::new(InfoPanel::new()));
        let info_command = info.clone();
        let weak = ui.as_weak();
        let command_tx = tx.clone();
        let command_closed = closed.clone();
        let command_closed_signal = closed_signal.clone();
        let command_logger = logger.clone();
        let command_shared = shared.clone();
        let command_input = input.clone();
        ui.on_command(move |command| {
            let u = weak.unwrap();
            match command.as_str() {
                "pointer" => {
                    if u.get_remote_shape() {
                        send(&command_tx, Command::Wire(viewer::wire(12, &[])), &u);
                    }
                    u.set_cursor_visible(false);
                    u.set_hide_local_cursor(false);
                    sync_system_cursor(&u, &command_input.borrow());
                }
                "minimize" => {
                    u.set_more_open(false);
                    u.set_hud_visible(false);
                    u.window().set_minimized(true);
                }
                "capture" => {
                    send(&command_tx, Command::Release, &u);
                    native::set_ime_enabled(native::hwnd(&u), u.get_text_open());
                    let result = if u.get_captured() {
                        keyboard::set(Some((native::hwnd(&u), command_tx.clone())))
                    } else {
                        keyboard::set(None)
                    };
                    if let Err(e) = result {
                        u.set_captured(false);
                        u.set_status(e.into());
                    }
                }
                "quality" => {
                    u.set_captured(false);
                    if let Err(e) = keyboard::set(None) {
                        u.set_status(e.into());
                    }
                    send(&command_tx, Command::Release, &u);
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
                    u.set_connected(false);
                    u.set_status("正在切换画质…".into());
                }
                "reconnect" => {
                    command_retry.borrow_mut().manual(Instant::now());
                    u.set_failed(false);
                    u.set_retry_text("正在重新连接…".into());
                    u.set_status("正在重新连接…".into());
                    send(&command_tx, Command::Reconnect, &u);
                }
                "audio" => send(&command_tx, Command::Audio(u.get_audio()), &u),
                "clipboard" => send(
                    &command_tx,
                    Command::Clipboard(u.get_clipboard(), String::new()),
                    &u,
                ),
                "text" => {
                    send(&command_tx, Command::Text(u.get_message_text().to_string()), &u);
                    u.set_message_text("".into());
                }
                "status" => {
                    let open=info_command.borrow_mut().toggle_status();
                    u.set_status_open(open);
                }
                "diagnostics" => {
                    let text = command_shared
                        .stats
                        .lock()
                        .expect("stats mutex")
                        .as_ref()
                        .map(|s| s.diagnostics.clone())
                        .unwrap_or_else(|| "尚未取得会话统计".into());
                    if let Err(e) = clipboard_win::set_clipboard_string(&text) {
                        u.set_status(format!("复制诊断失败：{e}").into());
                    } else if !view_only && u.get_clipboard() {
                        let normalized = clipboard_win::get_clipboard_string().unwrap_or_else(|_| text.clone());
                        command_input.borrow_mut().last_clipboard = normalized;
                        send(
                            &command_tx,
                            Command::Clipboard(true, clamp_clipboard(&text)),
                            &u,
                        );
                        u.set_status("诊断已复制并同步到远端剪贴板".into());
                    } else {
                        u.set_status("诊断已复制到剪贴板".into());
                    }
                }
                "upload-diagnostics" => {
                    let result = command_diagnostics.flush().and_then(|_| command_bridge.call(&serde_json::json!({"action":"upload-diagnostics"})));
                    match result {
                        Ok(reply) => if reply["ok"].as_bool() == Some(true) {
                            match reply["uploaded"].as_u64() {
                                Some(count) => u.set_status(format!("已上传 {count} 条日志").into()),
                                None => u.set_status("已上传部分/失败: 服务响应缺少 uploaded 数量".into()),
                            }
                        } else {
                            u.set_status(format!("已上传部分/失败: {}", reply["error"].as_str().unwrap_or("服务未确认上传成功")).into())
                        },
                        Err(error) => u.set_status(format!("上传诊断日志失败：{error}").into()),
                    }
                }
                "disconnect" => {
                    queue_viewer_log(&command_logger, "VIEWER_DISCONNECTED", "ended", "unknown", 0, None, None, false, command_retry.borrow().attempt(), "user_disconnect");
                    command_retry.borrow_mut().cancel();
                    if let Err(e) = keyboard::set(None) {
                        u.set_status(e.into());
                    }
                    send(&command_tx, Command::Release, &u);
                    command_closed.set(true);
                    command_closed_signal.store(true, Ordering::Release);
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
        ui.window().on_winit_window_event(move |_, event| {
            let u = weak.unwrap();
            match event {
                winit::event::WindowEvent::Focused(true) => {
                    native::set_ime_enabled(native::hwnd(&u), u.get_text_open());
                }
                winit::event::WindowEvent::Focused(false) => {
                    let mut i = event_input.borrow_mut();
                    i.moves = Moves::default();
                    i.buttons.fill(None);
                    i.mouse_in_video = false;
                    u.set_captured(false);
                    u.set_hide_local_cursor(false);
                    sync_system_cursor(&u, &i);
                    drop(i);
                    if let Err(e) = keyboard::set(None) {
                        u.set_status(e.into());
                    }
                    send(&event_tx, Command::Release, &u);
                }
                winit::event::WindowEvent::KeyboardInput {
                    event,
                    is_synthetic,
                    ..
                } if !*is_synthetic
                    && u.get_connected()
                    && !u.get_view_only()
                    && !u.get_captured()
                    && !u.get_text_open() =>
                {
                    if let Some(scan) = event
                        .physical_key
                        .to_scancode()
                        .and_then(keyboard::scancode_from_winit)
                    {
                        let down = event.state == winit::event::ElementState::Pressed;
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
                    event_input.borrow_mut().moves = Moves::default();
                    send(&event_tx, Command::Release, &u)
                }
                winit::event::WindowEvent::CursorMoved { position, .. } => {
                    let scale = u.window().scale_factor() as f64;
                    let (mx, my) = (position.x / scale, position.y / scale);
                    let was_hud = u.get_hud_visible();
                    // Keep the remote title bar and corner controls reachable.
                    if my <= 4.0 && (mx - u.get_viewport_width() as f64 / 2.).abs() <= 80.0
                        && event_input.borrow().buttons.iter().all(Option::is_none)
                    {
                        u.set_hud_visible(true);
                    } else if my > u.get_bar_height() as f64 + 16.0
                        && u.get_hud_visible() && !u.get_text_open() && !u.get_more_open()
                    {
                        u.set_hud_visible(false);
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
                    let pt = point(&u, &i);
                    i.moves = Moves::default();
                    if let Some((x, y)) = button_point(&mut i.buttons[index], pt, down) {
                        let mut p = x.to_le_bytes().to_vec();
                        p.extend_from_slice(&y.to_le_bytes());
                        p.push(index as u8);
                        p.push(down as u8);
                        send(&event_tx, Command::Wire(viewer::wire(3, &p)), &u);
                    }
                }
                winit::event::WindowEvent::MouseWheel { delta, .. }
                    if u.get_connected() && !u.get_view_only() =>
                {
                    let pt = {
                        let mut i = event_input.borrow_mut();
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
        let close_tx = tx.clone();
        let close_logger = logger.clone();
        ui.window().on_close_requested(move || {
            let u = weak.unwrap();
            queue_viewer_log(&close_logger, "VIEWER_DISCONNECTED", "ended", "unknown", u.get_network_health().max(0), None, None, false, 0, "window_closed");
            if let Err(e) = keyboard::set(None) {
                u.set_status(e.into());
            }
            send(&close_tx, Command::Release, &u);
            close_flag.set(true);
            close_signal.store(true, Ordering::Release);
            u.hide().expect("hide session");
            slint::CloseRequestResponse::KeepWindowShown
        });
        let uploaded = Arc::new(AtomicU64::new(0));
        let rendered = Arc::new(AtomicU64::new(0));
        let render_uploaded = uploaded.clone();
        let render_rendered = rendered.clone();
        let render_tx = tx.clone();
        let uploaded_peer = Arc::new(AtomicU32::new(0));
        let rendered_peer = uploaded_peer.clone();
        let frame_time = Arc::new(Mutex::new(None::<Instant>));
        let fixture_frames_count = Arc::new(AtomicU64::new(0));
        let upload_ms = Arc::new(Mutex::new(Vec::<f64>::new()));
        let drain_frame = {
            let weak = ui.as_weak();
            let shared = shared.clone();
            let uploaded = uploaded.clone();
            let uploaded_peer = uploaded_peer.clone();
            let frame_time = frame_time.clone();
            let fixture_frames_count = fixture_frames_count.clone();
            let upload_ms = upload_ms.clone();
            let closed_signal = closed_signal.clone();
            Arc::new(move || {
                if closed_signal.load(Ordering::Acquire) {
                    return;
                }
                let Some(u) = weak.upgrade() else {
                    return;
                };
                shared.clear_frame_wake_pending();
                let frame = shared.frame.lock().expect("frame mutex").take();
                let Some(frame) = frame else {
                    return;
                };
                let upload_started = Instant::now();
                uploaded_peer.store(frame.peer(), Ordering::Relaxed);
                match frame.to_slint_image() {
                    Ok((_, _, image)) => {
                        u.set_video(image);
                        *frame_time.lock().expect("frame time mutex") = Some(Instant::now());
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
        ui.window()
            .set_rendering_notifier(move |state, _| {
                if matches!(state, slint::RenderingState::AfterRendering) {
                    let new = render_uploaded.load(Ordering::Relaxed);
                    let old = render_rendered.swap(new, Ordering::Relaxed);
                    if new > old && render_tx.send(Command::Presented(rendered_peer.load(Ordering::Relaxed))).is_err() {
                        eprintln!("render acknowledgement: session ended");
                    }
                }
            })
            .map_err(|e| e.to_string())?;
        show_session(&ui)?;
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
        let mut phase = Phase::Connecting;
        let mut last_state = None::<u32>;
        let mut last_path = "unknown".to_owned();
        let mut last_rtt = None::<f64>;
        let mut last_fps = None::<f64>;
        let mut last_health = 0i32;
        let mut next_health_sample = Instant::now() + Duration::from_secs(10);
        let start = Instant::now();
        let mut fixture_sent = false;
        let mut fixture_move_count = 0u64;
        let mut fixture_key_pairs = 0u16;
        let mut fixture_next_key = Duration::from_secs(5);
        let mut next_clipboard = Instant::now();
        timer.start(TimerMode::Repeated, Duration::from_millis(16), move || {
            if timer_closed.get() {
                return;
            }
            let u = weak.unwrap();
            if display_tx.is_some() {
                let result = match session_monitor(&u) {
                    Ok(size) => native::decorate(&u).map(|_| {
                        native::set_ime_enabled(native::hwnd(&u), u.get_text_open());
                        (size.width, size.height)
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
            if u.get_captured() && !keyboard::active() {
                u.set_captured(false);
            }
            let now = Instant::now();
            if let Some((s, error)) = shared.state.lock().expect("state mutex").take() {
                phase = Phase::from_code(s);
                u.set_connected(s == 1);
                if s != 1 {
                    let mut i = input.borrow_mut();
                    i.moves = Moves::default();
                    i.buttons.fill(None);
                    u.set_pointer_kind(0);
                    u.set_cursor_visible(false);
                    u.set_hide_local_cursor(false);
                    sync_system_cursor(&u, &i);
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
                        r.progressed();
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
                    _ => r.progressed(),
                }
                drop(r);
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
                if s == 3 || s == 4 {
                    u.set_captured(false);
                    if let Err(e) = keyboard::set(None) {
                        u.set_status(e.into());
                    }
                }
            }
            timer_drain();
            let stats = shared.stats.lock().expect("stats mutex").clone();
            if let Some(stats) = stats.as_ref() {
                last_rtt = Some(stats.rtt);
                last_fps = Some(stats.fps);
                u.set_path(stats.path.clone().into());
                u.set_network(network_summary(stats.rtt, stats.fps).into());
                if stats.relayed && last_path != "relay" {
                    last_path = "relay".to_owned();
                    queue_viewer_log(&timer_logger, "VIEWER_RELAY_READY", match phase { Phase::Connecting => "connecting", Phase::Connected => "connected", Phase::Reconnecting => "reconnecting", Phase::Failed => "failed", Phase::Ended => "ended" }, &last_path, last_health, last_rtt, last_fps, false, timer_retry.borrow().attempt(), "relay_ready");
                }
            }
            {
                let mut r = timer_retry.borrow_mut();
                if r.take_due(now) {
                    u.set_retry_text(format!("正在重连 · 第 {} 次", r.attempt()).into());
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
            let frozen = matches!(phase, Phase::Connected | Phase::Reconnecting) && match *timer_frame_time.lock().expect("frame time mutex") {
                Some(at) => sessioninfo::video_frozen(at.elapsed()),
                None => false,
            };
            if frozen && phase == Phase::Connected && !u.get_status().contains("恢复中") && !u.get_path().contains("恢复中") {
                u.set_status("视频暂时中断，等待恢复".into());
            } else if !frozen && phase == Phase::Connected && u.get_status() == "视频暂时中断，等待恢复" {
                u.set_status("已连接".into());
            }
            let reconnect = sessioninfo::reconnect_visible(phase, frozen) || timer_retry.borrow().pending();
            let network_health = if reconnect || phase == Phase::Reconnecting || frozen {
                2
            } else if let Some(stats) = stats.as_ref() {
                if stats.rtt >= 160. || stats.fps < 12. {
                    2
                } else if stats.rtt >= 80. || stats.fps < 25. {
                    1
                } else {
                    0
                }
            } else {
                0
            };
            u.set_network_health(network_health);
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
              let mut p=320i32.to_le_bytes().to_vec();p.extend_from_slice(&180i32.to_le_bytes());send(&tx,Command::Wire(viewer::wire(2,&p)),&u);for down in [1u8,0]{let mut button=p.clone();button.extend_from_slice(&[0,down]);send(&tx,Command::Wire(viewer::wire(3,&button)),&u);}send(&tx,Command::Text("Rust viewer 中文 🧪".into()),&u);send(&tx,Command::Clipboard(true,"Rust clipboard fixture".into()),&u);fixture_sent=true;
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
            u.set_duration(format!("{:02}:{:02}", elapsed / 60, elapsed % 60).into());
            let messages = std::mem::take(&mut *shared.wire.lock().expect("wire mutex"));
            for raw in messages {
                if let Err(e) = cursor(&u, &mut input.borrow_mut(), &raw) {
                    u.set_status(e.into());
                }
            }
            if !fixture && !view_only && u.get_clipboard() && Instant::now() >= next_clipboard {
                if let Some(text) = shared.clipboard.lock().expect("clipboard mutex").take() {
                    match clipboard_win::set_clipboard_string(&text) {
                        Ok(()) => {
                            input.borrow_mut().last_clipboard =
                                clipboard_win::get_clipboard_string().unwrap_or(text);
                        }
                        Err(e) => u.set_status(format!("接收剪贴板失败：{e}").into()),
                    }
                } else if let Ok(text) = clipboard_win::get_clipboard_string() {
                    if text != input.borrow().last_clipboard {
                        input.borrow_mut().last_clipboard = text.clone();
                        if !text.contains('\0') && text.encode_utf16().count() <= 32768 {
                            send(&tx, Command::Clipboard(true, text), &u);
                        }
                    }
                }
                next_clipboard = Instant::now() + Duration::from_millis(250);
            }
        });
        Ok(Self {
            ui,
            timer,
            closed,
            closed_signal,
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
        self.closed_signal.store(true, Ordering::Release);
        self.timer.stop();
        if let Some(manager) = self.manager.take() {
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
        show_session(&ui).unwrap();
        let window = ui.as_weak();
        Timer::single_shot(Duration::from_millis(600), move || {
            let u = window.unwrap();
            let detected = session_monitor(&u).unwrap();
            u.window().with_winit_window(|w| {
                let monitor = w.current_monitor().unwrap();
                println!("client {:?}, monitor {:?}", w.inner_size(), monitor.size());
                assert!(w.fullscreen().is_some());
                assert_eq!(w.inner_size(), monitor.size());
                assert_eq!(detected, monitor.size());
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
            (255, Some(CursorIcon::Default)),
        ];
        for (kind, expected) in cases {
            assert_eq!(super::winit_cursor_for_pointer_kind(kind), expected, "kind={kind}");
        }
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

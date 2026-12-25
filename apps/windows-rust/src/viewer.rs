use crate::bridge::Bridge;
use serde_json::Value;
use std::{
    ffi::c_void,
    sync::{Arc, Mutex, mpsc},
    thread,
};
#[repr(C)]
#[derive(Clone, Copy)]
struct Bytes {
    data: *const u8,
    size: usize,
}
impl Bytes {
    fn from_slice(s: &[u8]) -> Self {
        Self {
            data: s.as_ptr(),
            size: s.len(),
        }
    }
    unsafe fn owned(self) -> Vec<u8> {
        if self.size == 0 {
            Vec::new()
        } else {
            unsafe { std::slice::from_raw_parts(self.data, self.size) }.to_vec()
        }
    }
}
#[repr(C)]
struct Signal {
    size: u32,
    id: u64,
    action: Bytes,
}
#[repr(C)]
struct Callbacks {
    size: u32,
    user: *mut c_void,
    state: Option<unsafe extern "C" fn(*mut c_void, u32, Bytes)>,
    signal: Option<unsafe extern "C" fn(*mut c_void, *const Signal)>,
    frame: Option<unsafe extern "C" fn(*mut c_void, *mut c_void)>,
    wire: Option<unsafe extern "C" fn(*mut c_void, Bytes)>,
    clipboard: Option<unsafe extern "C" fn(*mut c_void, Bytes)>,
    stats: Option<unsafe extern "C" fn(*mut c_void, *const CStats)>,
}
#[repr(C)]
struct Config {
    size: u32,
    abi: u32,
    info: Bytes,
    quality: Bytes,
    clipboard: u8,
    audio: u8,
    view_only: u8,
    callbacks: Callbacks,
}
#[repr(C)]
#[derive(Default)]
struct FrameInfo {
    size: u32,
    width: u32,
    height: u32,
    timestamp: i64,
    format: u32,
    storage: u32,
    planes: [*const u8; 3],
    strides: [u32; 3],
    handle: usize,
    acquire: u64,
    release: u64,
}
#[repr(C)]
struct CStats {
    size: u32,
    received: u64,
    decoded: u64,
    presented: u64,
    dropped: u64,
    rtt: f64,
    fps: f64,
    mbps: f64,
    jitter: f64,
    decode: f64,
    input: f64,
    lost: u64,
    packets: u64,
    applied: u64,
    width: u32,
    height: u32,
    relayed: u8,
    view_only: u8,
    hardware: u8,
    path: Bytes,
    diagnostics: Bytes,
    total_bytes: u64,
    loss_percent: f64,
    transport_dropped: u64,
}
unsafe extern "C" {
    fn rpv_create(c: *const Config, out: *mut *mut c_void) -> u32;
    fn rpv_start(s: *mut c_void) -> u32;
    fn rpv_signal_reply(s: *mut c_void, id: u64, status: u32, body: Bytes) -> u32;
    fn rpv_send_wire(s: *mut c_void, b: Bytes) -> u32;
    fn rpv_send_text(s: *mut c_void, b: Bytes) -> u32;
    fn rpv_set_audio(s: *mut c_void, b: u8) -> u32;
    fn rpv_set_clipboard(s: *mut c_void, enabled: u8, b: Bytes) -> u32;
    fn rpv_set_quality(s: *mut c_void, b: Bytes) -> u32;
    fn rpv_reconnect(s: *mut c_void) -> u32;
    fn rpv_release_held_input(s: *mut c_void) -> u32;
    fn rpv_presented_peer(s: *mut c_void, peer: u32) -> u32;
    fn rpv_frame_peer(f: *mut c_void) -> u32;
    fn rpv_close(s: *mut c_void) -> u32;
    fn rpv_destroy(s: *mut c_void);
    fn rpv_frame_retain(f: *mut c_void);
    fn rpv_frame_release(f: *mut c_void);
    fn rpv_frame_describe(f: *const c_void, info: *mut FrameInfo) -> u32;
}
pub struct Frame(*mut c_void);
unsafe impl Send for Frame {}
impl Drop for Frame {
    fn drop(&mut self) {
        unsafe {
            rpv_frame_release(self.0);
        }
    }
}
impl Frame {
    pub fn peer(&self) -> u32 { unsafe { rpv_frame_peer(self.0) } }
    pub fn to_slint_image(&self) -> Result<(u32, u32, slint::Image), String> {
        let mut info = FrameInfo {
            size: std::mem::size_of::<FrameInfo>() as u32,
            ..Default::default()
        };
        if unsafe { rpv_frame_describe(self.0, &mut info) } != 0
            || info.format != 0
            || info.storage != 0
            || info.strides[0] != info.width * 4
        {
            return Err("视频帧 ABI 无效".into());
        }
        let len = (info.width * info.height * 4) as usize;
        let src = unsafe { std::slice::from_raw_parts(info.planes[0], len) };
        let buffer = slint::SharedPixelBuffer::<slint::Rgba8Pixel>::clone_from_slice(
            src,
            info.width,
            info.height,
        );
        Ok((info.width, info.height, slint::Image::from_rgba8(buffer)))
    }
}
#[derive(Clone)]
pub struct Stats {
    pub rtt: f64,
    pub fps: f64,
    pub mbps: f64,
    pub total_bytes: u64,
    pub loss_percent: f64,
    pub dropped: u64,
    pub width: u32,
    pub height: u32,
    pub path: String,
    pub diagnostics: String,
    pub hardware: bool,
    pub relayed: bool,
}
type FrameWake = Arc<dyn Fn() + Send + Sync>;
pub struct Shared {
    diagnostics_upload: crate::diagnostics::Upload,
    pub frame: Mutex<Option<Frame>>,
    frame_wake: Mutex<Option<FrameWake>>,
    frame_wake_pending: std::sync::atomic::AtomicBool,
    pub state: Mutex<Option<(u32, String)>>,
    pub stats: Mutex<Option<Stats>>,
    pub stats_dirty: std::sync::atomic::AtomicBool,
    pub wire: Mutex<Vec<Vec<u8>>>,
    pub clipboard: Mutex<Option<String>>,
    signals: mpsc::Sender<(u64, Vec<u8>)>,
    commands: mpsc::Sender<Command>,
    pub ui_dropped: std::sync::atomic::AtomicU64,
}
impl Shared {
    pub fn set_frame_wake(&self, f: impl Fn() + Send + Sync + 'static) {
        *self.frame_wake.lock().expect("frame wake mutex") = Some(Arc::new(f));
    }
    pub fn clear_frame_wake(&self) {
        *self.frame_wake.lock().expect("frame wake mutex") = None;
        self.frame.lock().expect("frame mutex").take();
        self.clear_frame_wake_pending();
    }
    pub fn clear_frame_wake_pending(&self) {
        self.frame_wake_pending
            .store(false, std::sync::atomic::Ordering::Release);
    }
    pub fn has_pending_frame(&self) -> bool {
        self.frame.lock().expect("frame mutex").is_some()
    }
}
unsafe fn shared<'a>(u: *mut c_void) -> &'a Shared {
    unsafe { &*(u.cast::<Shared>()) }
}
unsafe extern "C" fn on_state(u: *mut c_void, s: u32, e: Bytes) {
    unsafe { shared(u) }.diagnostics_upload.record(format!("VIEWER_STATE state={s}"), true);
    let data = unsafe { e.owned() };
    let value = String::from_utf8(data).unwrap_or_else(|_| "core 返回无效错误文本".into());
    *unsafe { shared(u) }.state.lock().expect("state mutex") = Some((s, value));
}
unsafe extern "C" fn on_signal(u: *mut c_void, r: *const Signal) {
    let r = unsafe { &*r };
    let s = unsafe { shared(u) };
    if s.signals.send((r.id, unsafe { r.action.owned() })).is_err() {
        *s.state.lock().expect("state mutex") = Some((3, "信令线程已退出".into()));
    }
}
unsafe extern "C" fn on_frame(u: *mut c_void, f: *mut c_void) {
    unsafe { rpv_frame_retain(f) };
    let s = unsafe { shared(u) };
    {
        let mut slot = s.frame.lock().expect("frame mutex");
        if slot.replace(Frame(f)).is_some() {
            s.ui_dropped
                .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        }
    }
    if !s
        .frame_wake_pending
        .swap(true, std::sync::atomic::Ordering::AcqRel)
    {
        let wake = s.frame_wake.lock().expect("frame wake mutex").clone();
        if let Some(wake) = wake {
            wake();
        } else {
            s.clear_frame_wake_pending();
        }
    }
}
unsafe extern "C" fn on_wire(u: *mut c_void, b: Bytes) {
    let mut messages = unsafe { shared(u) }.wire.lock().expect("wire mutex");
    if messages.len() == 64 {
        // The welcome carries the session coordinate system. Evict cursor updates first.
        let index = usize::from(messages[0].get(5) == Some(&1));
        messages.remove(index);
    }
    let raw = unsafe { b.owned() };
    if raw.get(5) == Some(&1) {
        messages.clear();
    }
    messages.push(raw);
}
unsafe extern "C" fn on_clipboard(u: *mut c_void, b: Bytes) {
    let data = unsafe { b.owned() };
    match String::from_utf8(data) {
        Ok(s) => {
            *unsafe { shared(u) }
                .clipboard
                .lock()
                .expect("clipboard mutex") = Some(s)
        }
        Err(_) => {
            *unsafe { shared(u) }.state.lock().expect("state mutex") =
                Some((3, "远端剪贴板编码无效".into()))
        }
    }
}
unsafe extern "C" fn on_stats(u: *mut c_void, b: *const CStats) {
    let b = unsafe { &*b };
    let s = unsafe { shared(u) };
    s.diagnostics_upload.record(format!(
        "VIEWER_MEDIA_SAMPLE rtt_ms={} fps={} mbps={} jitter_ms={} decode_ms={} input_ms={} lost={} packets={} dropped={} received={} presented={} width={} height={} path={}",
        crate::diagnostics::metric(b.rtt), crate::diagnostics::metric(b.fps), crate::diagnostics::metric(b.mbps),
        crate::diagnostics::metric(b.jitter), crate::diagnostics::metric(b.decode), crate::diagnostics::metric(b.input),
        b.lost,b.packets,b.dropped,b.received,b.presented,b.width,b.height,if b.relayed!=0 {"relay"} else {"unknown"}
    ), false);
    let path = String::from_utf8(unsafe { b.path.owned() }).expect("core UTF-8 path");
    let diagnostics =
        String::from_utf8(unsafe { b.diagnostics.owned() }).expect("core UTF-8 diagnostics");
    if s.commands.send(Command::Diagnostic(diagnostics.clone())).is_err() {
        eprintln!("session diagnostic writer has ended");
    }
    *s.stats.lock().expect("stats mutex") = Some(Stats {
        rtt: b.rtt,
        fps: b.fps,
        mbps: b.mbps,
        total_bytes: b.total_bytes,
        loss_percent: b.loss_percent,
        dropped: b.transport_dropped,
        width: b.width,
        height: b.height,
        path,
        diagnostics,
        hardware: b.hardware != 0,
        relayed: b.relayed != 0,
    });
    s.stats_dirty.store(true, std::sync::atomic::Ordering::Release);
}
pub enum Command {
    Diagnostic(String),
    Wire(Vec<u8>),
    Text(String),
    Audio(bool),
    Clipboard(bool, Option<String>),
    Quality(String),
    /// Rebuild the media and input connections over the same authenticated handle.
    Reconnect,
    Release,
    Presented(u32),
    Close,
    Reply(u64, u32, Vec<u8>),
}
pub struct Manager {
    pub shared: Arc<Shared>,
    pub tx: mpsc::Sender<Command>,
    owner: Option<thread::JoinHandle<()>>,
}
impl Manager {
    pub fn start(
        bridge: Bridge,
        mut info: Value,
        quality: String,
        view_only: bool,
        audio_enabled: bool,
        diagnostics_upload: crate::diagnostics::Upload,
        display: mpsc::Receiver<Result<(u32, u32, u32), String>>,
    ) -> Self {
        let (tx, rx) = mpsc::channel();
        let (signals, signal_rx) = mpsc::channel();
        let shared = Arc::new(Shared {
            diagnostics_upload: diagnostics_upload.clone(),
            frame: Mutex::new(None),
            frame_wake: Mutex::new(None),
            frame_wake_pending: std::sync::atomic::AtomicBool::new(false),
            state: Mutex::new(None),
            stats: Mutex::new(None),
            stats_dirty: std::sync::atomic::AtomicBool::new(false),
            wire: Mutex::new(Vec::new()),
            clipboard: Mutex::new(None),
            signals,
            commands: tx.clone(),
            ui_dropped: std::sync::atomic::AtomicU64::new(0),
        });
        let owner_shared = shared.clone();
        let reply_tx = tx.clone();
        let disconnect_bridge = bridge.clone();
        let disconnect_handle = info["handle"].as_str().expect("viewer handle").to_owned();
        let log_path = bridge.source_directory.as_ref().expect("file-backed session bridge")
            .join(format!("native-viewer-{}-{}.log",std::process::id(),chrono::Utc::now().timestamp_millis()));
        let owner = thread::spawn(move || {
            use std::io::Write;
            // Slint creates the native window on the event loop, after show() returns.
            let dimensions = display.recv()
                .map_err(|_| "全屏窗口已关闭".to_string())
                .and_then(|result| result);
            let (width, height, dpi) = match dimensions {
                Ok(size) => size,
                Err(reason) => {
                    *owner_shared.state.lock().expect("state mutex") = Some((3, reason));
                    if let Err(e) = disconnect_bridge.call(&serde_json::json!({"action":"disconnect","handle":disconnect_handle})) {
                        eprintln!("failed session cleanup: {e}");
                    }
                    return;
                }
            };
            info["viewerWidth"] = width.into();
            info["viewerHeight"] = height.into();
            info["viewerDpi"] = dpi.into();
            let info_bytes = serde_json::to_vec(&info).expect("viewer info JSON");
            let mut diagnostics_file = match std::fs::OpenOptions::new().create_new(true).write(true).open(&log_path) {
                Ok(file) => file,
                Err(e) => {
                    *owner_shared.state.lock().expect("state mutex")=Some((3,format!("诊断日志创建失败：{e}")));
                    if let Err(e)=disconnect_bridge.call(&serde_json::json!({"action":"disconnect","handle":disconnect_handle})){eprintln!("failed session cleanup: {e}");}
                    return;
                }
            };
            let (diag_tx, diag_rx) = mpsc::sync_channel::<String>(64);
            let diag_shared = owner_shared.clone();
            let diag_writer = thread::spawn(move || {
                while let Ok(text) = diag_rx.recv() {
                    if let Err(e) = writeln!(diagnostics_file, "{}\n{}", chrono::Utc::now().to_rfc3339(), text) {
                        *diag_shared.state.lock().expect("state mutex") =
                            Some((3, format!("诊断日志写入失败：{e}")));
                        break;
                    }
                }
            });
            let transport = thread::spawn(move || {
                while let Ok((id, body)) = signal_rx.recv() {
                    if id == 0 {
                        break;
                    }
                    let result = serde_json::from_slice::<Value>(&body)
                        .map_err(|e| e.to_string())
                        .and_then(|v| bridge.call(&v));
                    let (status, body) = match result {
                        Ok(v) => (200, serde_json::to_vec(&v).expect("bridge JSON")),
                        Err(e) => (
                            500,
                            serde_json::to_vec(&serde_json::json!({"error":e}))
                                .expect("error JSON"),
                        ),
                    };
                    if reply_tx.send(Command::Reply(id, status, body)).is_err() {
                        break;
                    }
                }
            });
            let c = Config {
                size: std::mem::size_of::<Config>() as u32,
                abi: 1,
                info: Bytes::from_slice(&info_bytes),
                quality: Bytes::from_slice(quality.as_bytes()),
                clipboard: (!view_only) as u8,
                audio: audio_enabled as u8,
                view_only: view_only as u8,
                callbacks: Callbacks {
                    size: std::mem::size_of::<Callbacks>() as u32,
                    user: Arc::as_ptr(&owner_shared) as *mut c_void,
                    state: Some(on_state),
                    signal: Some(on_signal),
                    frame: Some(on_frame),
                    wire: Some(on_wire),
                    clipboard: Some(on_clipboard),
                    stats: Some(on_stats),
                },
            };
            let mut session = std::ptr::null_mut();
            let result = unsafe { rpv_create(&c, &mut session) };
            if result != 0 {
                *owner_shared.state.lock().expect("state mutex") =
                    Some((3, format!("viewer 初始化失败（{result}）")));
                return;
            }
            unsafe {
                rpv_start(session);
            }
            while let Ok(cmd) = rx.recv() {
                let code = unsafe {
                    match cmd {
                        Command::Diagnostic(text) => {
                            let _ = diag_tx.try_send(text);
                            0
                        }
                        Command::Wire(b) => rpv_send_wire(session, Bytes::from_slice(&b)),
                        Command::Text(s) => rpv_send_text(session, Bytes::from_slice(s.as_bytes())),
                        Command::Audio(v) => rpv_set_audio(session, v as u8),
                        Command::Clipboard(v, s) => {
                            let bytes = match s.as_deref() {
                                None => Bytes {
                                    data: std::ptr::null(),
                                    size: 0,
                                },
                                Some("") => Bytes {
                                    data: std::ptr::NonNull::<u8>::dangling().as_ptr(),
                                    size: 0,
                                },
                                Some(text) => Bytes::from_slice(text.as_bytes()),
                            };
                            rpv_set_clipboard(session, v as u8, bytes)
                        }
                        Command::Quality(s) => {
                            rpv_set_quality(session, Bytes::from_slice(s.as_bytes()))
                        }
                        Command::Reconnect => rpv_reconnect(session),
                        Command::Release => rpv_release_held_input(session),
                        Command::Presented(peer) => rpv_presented_peer(session, peer),
                        Command::Reply(id, status, b) => {
                            rpv_signal_reply(session, id, status, Bytes::from_slice(&b))
                        }
                        Command::Close => {
                            rpv_close(session);
                            break;
                        }
                    }
                };
                if code != 0 {
                    *owner_shared.state.lock().expect("state mutex") =
                        Some((3, format!("viewer 操作失败（{code}）")));
                }
            }
            unsafe {
                rpv_destroy(session);
            }
            drop(diag_tx);
            let _ = diag_writer.join();
            diagnostics_upload.finish();
            if let Err(e) = disconnect_bridge
                .call(&serde_json::json!({"action":"disconnect","handle":disconnect_handle}))
            {
                eprintln!("Disconnect request failed: {e}");
            }
            // Dropping the sender ends the transport after its bounded in-flight request.
            if owner_shared.signals.send((0, Vec::new())).is_err() {
                eprintln!("signal transport already stopped");
            }
            drop(owner_shared);
            drop(transport); // Its completion holds no core pointer or UI object.
        });
        Self {
            shared,
            tx,
            owner: Some(owner),
        }
    }
    pub fn finish(mut self) {
        let _ = self.tx.send(Command::Close);
        if let Some(owner) = self.owner.take() {
            thread::spawn(move || {
                if owner.join().is_err() {
                    eprintln!("viewer owner failed");
                }
            });
        }
    }
}
pub fn wire(kind: u8, payload: &[u8]) -> Vec<u8> {
    let mut b = Vec::with_capacity(24 + payload.len());
    b.extend_from_slice(&0x31504452u32.to_le_bytes());
    b.push(1);
    b.push(kind);
    b.extend_from_slice(&(payload.len() as u16).to_le_bytes());
    b.extend_from_slice(&0u64.to_le_bytes());
    b.extend_from_slice(&0u64.to_le_bytes());
    b.extend_from_slice(payload);
    b
}

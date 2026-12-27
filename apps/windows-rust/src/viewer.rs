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
    acquire_pixels: Option<unsafe extern "C" fn(*mut c_void, u32, u32, *mut *mut u8) -> *mut c_void>,
    release_pixels: Option<unsafe extern "C" fn(*mut c_void)>,
    stream: Option<unsafe extern "C" fn(*mut c_void, u64, Bytes, Bytes)>,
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
    idle: u8,
    idle_epoch: u32,
    generation: u64,
    idle_revision: u64,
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
    fn rpv_frame_generation(f: *mut c_void) -> u64;
    fn rpv_frame_pixels(f: *mut c_void) -> *const c_void;
    fn rpv_close(s: *mut c_void) -> u32;
    fn rpv_destroy(s: *mut c_void);
    fn rpv_frame_retain(f: *mut c_void);
    fn rpv_frame_release(f: *mut c_void);
    fn rpv_frame_describe(f: *const c_void, info: *mut FrameInfo) -> u32;
}
type Pixels = slint::SharedPixelBuffer<slint::Rgba8Pixel>;

#[derive(Default)]
struct PixelPool {
    slots: [Option<Pixels>; 2],
    next: usize,
}

struct PixelLease {
    pool: Arc<Mutex<PixelPool>>,
    slot: usize,
    buffer: Pixels,
}

impl PixelLease {
    fn acquire(pool: &Arc<Mutex<PixelPool>>, width: u32, height: u32) -> Self {
        let mut state = pool.lock().expect("pixel pool mutex");
        let slot = state.next;
        state.next ^= 1;
        let buffer = state.slots[slot].take()
            .filter(|p| p.width() == width && p.height() == height)
            .unwrap_or_else(|| Pixels::new(width, height));
        Self { pool: pool.clone(), slot, buffer }
    }
    fn recycle(self) {
        self.pool.lock().expect("pixel pool mutex").slots[self.slot] = Some(self.buffer);
    }
}

// The decoder alone writes the buffer before on_frame. A renderer that still
// owns an older snapshot is protected by SharedPixelBuffer's copy-on-write.
unsafe extern "C" fn acquire_pixels(
    u: *mut c_void, width: u32, height: u32, out: *mut *mut u8,
) -> *mut c_void {
    if out.is_null() || !(1..=16384).contains(&width) || !(1..=16384).contains(&height) {
        return std::ptr::null_mut();
    }
    let mut lease = Box::new(PixelLease::acquire(&unsafe { shared(u) }.pixels, width, height));
    unsafe { *out = lease.buffer.make_mut_bytes().as_mut_ptr() };
    Box::into_raw(lease).cast()
}
unsafe extern "C" fn release_pixels(owner: *mut c_void) {
    let lease = unsafe { Box::from_raw(owner.cast::<PixelLease>()) };
    lease.recycle();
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
    pub fn generation(&self) -> u64 { unsafe { rpv_frame_generation(self.0) } }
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
        // The native reference held by Frame keeps the lease alive until
        // Slint has acquired a shared reference. No pixel copy on the UI thread.
        let ptr = unsafe { rpv_frame_pixels(self.0) }.cast::<PixelLease>();
        let lease = unsafe { ptr.as_ref() }.ok_or("视频帧缺少像素缓冲")?;
        let buffer = lease.buffer.clone();
        if buffer.width() != info.width || buffer.height() != info.height ||
            buffer.as_bytes().as_ptr() != info.planes[0] {
            return Err("视频帧像素缓冲无效".into());
        }
        Ok((info.width, info.height, slint::Image::from_rgba8(buffer)))
    }
}
#[derive(Clone)]
#[cfg_attr(test, derive(Default))]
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
    pub idle: bool,
    pub idle_epoch: u32,
    pub generation: u64,
    pub idle_revision: u64,
}
#[derive(Clone, Debug)]
pub struct LifecycleSnapshot {
    pub state_code: u32,
    pub phase: String,
    pub status: String,
    pub last_error: String,
    pub reconnect_attempts: usize,
    pub generation: u64,
    pub metadata: Value,
    pub timeline: Vec<String>,
}
impl LifecycleSnapshot {
    fn phase_for(state_code: u32) -> &'static str {
        match state_code {
            0 => "connecting",
            1 => "connected",
            2 => "reconnecting",
            3 => "failed",
            _ => "ended",
        }
    }
    fn new(state_code: u32, status: String, metadata: Value, generation: u64) -> Self {
        let phase = Self::phase_for(state_code).to_owned();
        let last_error = (state_code == 3).then(|| status.clone()).unwrap_or_default();
        Self {
            state_code,
            phase,
            status,
            last_error,
            reconnect_attempts: 0,
            generation,
            metadata,
            timeline: Vec::new(),
        }
    }
}
type FrameWake = Arc<dyn Fn() + Send + Sync>;
pub struct Shared {
    diagnostics_upload: crate::diagnostics::Upload,
    pub frame: Mutex<Option<Frame>>,
    pixels: Arc<Mutex<PixelPool>>,
    generation: std::sync::atomic::AtomicU64,
    frame_wake: Mutex<Option<FrameWake>>,
    frame_wake_pending: std::sync::atomic::AtomicBool,
    pub state: Mutex<Option<(u32, String)>>,
    pub stream: Mutex<Option<(String, String)>>,
    pub stats: Mutex<Option<Stats>>,
    pub lifecycle: Mutex<Option<LifecycleSnapshot>>,
    pub last_diagnostics: Mutex<Option<String>>,
    pub stats_dirty: std::sync::atomic::AtomicBool,
    pub wire: Mutex<Vec<Vec<u8>>>,
    pub clipboard: Mutex<Option<String>>,
    signals: mpsc::Sender<(u64, Vec<u8>)>,
    commands: mpsc::Sender<Command>,
    pub ui_dropped: std::sync::atomic::AtomicU64,
}
impl Shared {
    pub fn generation(&self) -> u64 {
        self.generation.load(std::sync::atomic::Ordering::Acquire)
    }
    // The native signaling thread owns generation changes. In particular a
    // rejected quality request must leave the live frame, idle state and input intact.
    fn begin_stream(&self, generation: u64) {
        let mut slot = self.frame.lock().expect("frame mutex");
        if generation == self.generation() { return; }
        self.generation.store(generation, std::sync::atomic::Ordering::Release);
        slot.take();
        self.clear_frame_wake_pending();
        self.stats.lock().expect("stats mutex").take();
        self.wire.lock().expect("wire mutex").clear();
        self.clipboard.lock().expect("clipboard mutex").take();
    }

    pub fn update_lifecycle(
        &self,
        state_code: u32,
        status: impl Into<String>,
        last_error: impl Into<String>,
        reconnect_attempts: usize,
        metadata: Value,
    ) {
        let status = status.into();
        let last_error = last_error.into();
        let generation = self.generation();
        let mut slot = self.lifecycle.lock().expect("lifecycle mutex");
        let snapshot = slot.get_or_insert_with(|| {
            LifecycleSnapshot::new(state_code, status.clone(), metadata.clone(), generation)
        });
        let changed = snapshot.state_code != state_code
            || snapshot.status != status
            || snapshot.last_error != last_error
            || snapshot.reconnect_attempts != reconnect_attempts
            || snapshot.generation != generation;
        snapshot.state_code = state_code;
        snapshot.phase = LifecycleSnapshot::phase_for(state_code).to_owned();
        snapshot.status = status.clone();
        snapshot.last_error = last_error;
        snapshot.reconnect_attempts = reconnect_attempts;
        snapshot.generation = generation;
        if !metadata.is_null() && metadata != serde_json::json!({}) {
            snapshot.metadata = metadata;
        }
        if changed {
            snapshot.timeline.push(format!(
                "state_code={state_code} phase={} status={status}",
                snapshot.phase
            ));
            if snapshot.timeline.len() > 64 {
                snapshot.timeline.remove(0);
            }
        }
    }

    pub fn record_failure(&self, reason: impl Into<String>) {
        let reason = reason.into();
        *self.last_diagnostics.lock().expect("last diagnostics mutex") = Some(reason.clone());
        self.update_lifecycle(3, reason.clone(), reason, 0, serde_json::json!({}));
    }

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
unsafe extern "C" fn on_stream(u: *mut c_void, generation: u64, quality: Bytes, error: Bytes) {
    let shared = unsafe { shared(u) };
    shared.begin_stream(generation);
    let quality = String::from_utf8_lossy(&unsafe { quality.owned() }).into_owned();
    let error = String::from_utf8_lossy(&unsafe { error.owned() }).into_owned();
    *shared.stream.lock().expect("stream mutex") = Some((quality, error));
}
unsafe extern "C" fn on_state(u: *mut c_void, s: u32, e: Bytes) {
    let owner = unsafe { shared(u) };
    let data = unsafe { e.owned() };
    let value = String::from_utf8_lossy(&data).into_owned();
    // Persist the terminal state before any live transport state is cleared.
    // The last media sample remains available for post-failure diagnostics.
    owner.update_lifecycle(s, value.clone(), (s == 3).then_some(value.clone()).unwrap_or_default(), 0, serde_json::json!({}));
    if !value.is_empty() {
        *owner.last_diagnostics.lock().expect("last diagnostics mutex") = Some(value.clone());
    }
    if s == 3 || s == 4 {
        owner.frame.lock().expect("frame mutex").take();
        owner.clear_frame_wake_pending();
        owner.clipboard.lock().expect("clipboard mutex").take();
        owner.wire.lock().expect("wire mutex").clear();
    }
    owner.diagnostics_upload.record(format!("VIEWER_STATE state={s}"), true);
    *owner.state.lock().expect("state mutex") = Some((s, value));
}
unsafe extern "C" fn on_signal(u: *mut c_void, r: *const Signal) {
    let r = unsafe { &*r };
    let s = unsafe { shared(u) };
    if s.signals.send((r.id, unsafe { r.action.owned() })).is_err() {
        *s.state.lock().expect("state mutex") = Some((3, "信令线程已退出".into()));
    }
}
fn bridge_error_status(error: &str) -> u32 {
    error
        .rsplit_once("HTTP ")
        .and_then(|(_, code)| code.trim_end_matches(')').parse::<u16>().ok())
        .filter(|code| (100..=599).contains(code))
        .map(u32::from)
        .unwrap_or(500)
}
unsafe extern "C" fn on_frame(u: *mut c_void, f: *mut c_void) {
    unsafe { rpv_frame_retain(f) };
    let s = unsafe { shared(u) };
    {
        let mut slot = s.frame.lock().expect("frame mutex");
        let frame = Frame(f);
        if frame.generation() != s.generation() {
            return;
        }
        if slot.replace(frame).is_some() {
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
// The native ABI carries these four audio measurements in the diagnostics text.
// Keep the core's precision for quiet audio and never upload free-form event text.
fn audio_metrics(diagnostics: &str) -> String {
    let line = diagnostics.lines().find(|line| line.starts_with("audio_packets_received="));
    let field = |key: &str| line?.split_ascii_whitespace().find_map(|s| s.strip_prefix(key));
    let counter = |key| field(key).and_then(|s| s.parse::<u64>().ok())
        .map_or_else(|| "-".to_owned(), |n| n.to_string());
    let packets = counter("audio_packets_received=");
    let samples = counter("audio_samples_received=");
    let energy = field("audio_energy=").and_then(|s| s.parse::<f64>().ok())
        .filter(|n| n.is_finite() && n.abs() <= 1_000_000_000.)
        .map_or_else(|| "-".to_owned(), |n| format!("{n:.3}"));
    let playout = field("audio_playout=").filter(|v| matches!(*v, "0" | "1")).unwrap_or("-");
    format!("audio_packets_received={packets} audio_samples_received={samples} audio_energy={energy} audio_playout={playout}")
}

unsafe extern "C" fn on_stats(u: *mut c_void, b: *const CStats) {
    let b = unsafe { &*b };
    let s = unsafe { shared(u) };
    if b.generation != s.generation() { return; }
    let diagnostics = String::from_utf8_lossy(&unsafe { b.diagnostics.owned() }).into_owned();
    s.diagnostics_upload.record(format!(
        "VIEWER_MEDIA_SAMPLE rtt_ms={} fps={} mbps={} jitter_ms={} decode_ms={} input_ms={} lost={} packets={} dropped={} received={} presented={} width={} height={} path={} {}",
        crate::diagnostics::metric(b.rtt), crate::diagnostics::metric(b.fps), crate::diagnostics::metric(b.mbps),
        crate::diagnostics::metric(b.jitter), crate::diagnostics::metric(b.decode), crate::diagnostics::metric(b.input),
        b.lost,b.packets,b.dropped,b.received,b.presented,b.width,b.height,if b.relayed!=0 {"relay"} else {"unknown"},
        audio_metrics(&diagnostics)
    ), false);
    let path = String::from_utf8_lossy(&unsafe { b.path.owned() }).into_owned();
    *s.last_diagnostics.lock().expect("last diagnostics mutex") = Some(diagnostics.clone());
    if s.commands.send(Command::Diagnostic(diagnostics.clone())).is_err() {
        eprintln!("session diagnostic writer has ended");
    }
    // Publish and acknowledge the dirty bit under the same lock as the sample,
    // so a concurrent UI tick cannot count one snapshot twice.
    let mut stats = s.stats.lock().expect("stats mutex");
    *stats = Some(Stats {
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
        idle: b.idle != 0,
        idle_epoch: b.idle_epoch,
        generation: b.generation,
        idle_revision: b.idle_revision,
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
/// Own the bridge slot from the admission reply through panel setup and
/// native teardown. Use the issuing bridge even if window.json is replaced.
pub struct Admission {
    pub bridge: Bridge,
    handle: String,
}
impl Admission {
    pub fn new(bridge: Bridge, info: &Value) -> Result<Self, String> {
        let handle = info["handle"].as_str().filter(|h| !h.is_empty()).ok_or("会话缺少 handle")?;
        Ok(Self { bridge, handle: handle.to_owned() })
    }
}
impl Drop for Admission {
    fn drop(&mut self) {
        if let Err(e) = self.bridge.call(&serde_json::json!({"action":"disconnect","handle":self.handle})) {
            eprintln!("Disconnect request failed: {e}");
        }
    }
}

pub struct Manager {
    pub shared: Arc<Shared>,
    pub tx: mpsc::Sender<Command>,
    owner: Option<thread::JoinHandle<()>>,
}
impl Manager {
    pub fn start(
        admission: Admission,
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
            pixels: Default::default(),
            generation: std::sync::atomic::AtomicU64::new(0),
            frame_wake: Mutex::new(None),
            frame_wake_pending: std::sync::atomic::AtomicBool::new(false),
            state: Mutex::new(None),
            stream: Mutex::new(None),
            stats: Mutex::new(None),
            lifecycle: Mutex::new(None),
            last_diagnostics: Mutex::new(None),
            stats_dirty: std::sync::atomic::AtomicBool::new(false),
            wire: Mutex::new(Vec::new()),
            clipboard: Mutex::new(None),
            signals,
            commands: tx.clone(),
            ui_dropped: std::sync::atomic::AtomicU64::new(0),
        });
        shared.update_lifecycle(
            0,
            "正在连接…",
            "",
            0,
            serde_json::json!({"view_only": view_only, "audio_enabled": audio_enabled}),
        );
        let owner_shared = shared.clone();
        let reply_tx = tx.clone();
        let bridge = admission.bridge.clone();
        static NEXT_LOG: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
        let log_id = NEXT_LOG.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        let log_path = bridge.source_directory.as_ref().expect("file-backed session bridge")
            .join(format!("native-viewer-{}-{}-{log_id}.log", std::process::id(), chrono::Utc::now().timestamp_millis()));
        let owner = thread::spawn(move || {
            use std::io::Write;
            // Slint creates the native window on the event loop, after show() returns.
            let dimensions = display.recv()
                .map_err(|_| "全屏窗口已关闭".to_string())
                .and_then(|result| result);
            let (width, height, dpi) = match dimensions {
                Ok(size) => size,
                Err(reason) => {
                    owner_shared.record_failure(reason.clone());
                    *owner_shared.state.lock().expect("state mutex") = Some((3, reason));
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
                    let reason = format!("诊断日志创建失败：{e}");
                    owner_shared.record_failure(reason.clone());
                    *owner_shared.state.lock().expect("state mutex")=Some((3,reason));
                    return;
                }
            };
            let c = Config {
                size: std::mem::size_of::<Config>() as u32,
                abi: 3,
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
                    acquire_pixels: Some(acquire_pixels),
                    release_pixels: Some(release_pixels),
                    stream: Some(on_stream),
                },
            };
            let mut session = std::ptr::null_mut();
            let result = unsafe { rpv_create(&c, &mut session) };
            if result != 0 {
                let reason = format!("viewer 初始化失败（{result}）");
                let mut state = owner_shared.state.lock().expect("state mutex");
                if !matches!(&*state, Some((3, reason)) if !reason.is_empty()) {
                    *state = Some((3, reason.clone()));
                }
                drop(state);
                owner_shared.record_failure(reason);
                diagnostics_upload.finish();
                return;
            }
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
                        .and_then(|v| bridge.signal(&v));
                    let (status, body) = match result {
                        Ok(v) => (200, serde_json::to_vec(&v).expect("bridge JSON")),
                        Err(e) => (
                            bridge_error_status(&e),
                            serde_json::to_vec(&serde_json::json!({"error":e}))
                                .expect("error JSON"),
                        ),
                    };
                    if reply_tx.send(Command::Reply(id, status, body)).is_err() {
                        break;
                    }
                }
            });
            let start_result = unsafe { rpv_start(session) };
            if start_result != 0 {
                let reason = format!("viewer 启动失败（{start_result}）");
                owner_shared.record_failure(reason.clone());
                *owner_shared.state.lock().expect("state mutex") = Some((3, reason));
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
                    let reason = format!("viewer 操作失败（{code}）");
                    owner_shared.record_failure(reason.clone());
                    *owner_shared.state.lock().expect("state mutex") = Some((3, reason));
                }
            }
            unsafe {
                rpv_destroy(session);
            }
            drop(diag_tx);
            let _ = diag_writer.join();
            diagnostics_upload.finish();
            // Dropping the sender ends the transport after its bounded in-flight request.
            if owner_shared.signals.send((0, Vec::new())).is_err() {
                eprintln!("signal transport already stopped");
            }
            drop(owner_shared);
            if transport.join().is_err() {
                eprintln!("signal transport failed");
            }
            drop(admission);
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn media_audio_fields_preserve_precision_and_exclude_events() {
        let audio = "audio_packets_received=42 audio_samples_received=48000 audio_energy=0.003 audio_playout=1";
        let diagnostics = format!("RTT 85 ms\n{audio} other=123\nEVENT audio_playout=0\n");
        assert_eq!(audio_metrics(&diagnostics), audio);
        let unknown = "audio_packets_received=- audio_samples_received=- audio_energy=- audio_playout=-";
        assert_eq!(audio_metrics(""), unknown);
        assert_eq!(audio_metrics("audio_packets_received=bad audio_samples_received=-1 audio_energy=NaN audio_playout=2"), unknown);
    }

    #[test]
    fn bridge_status_is_preserved_for_signal_replies() {
        assert_eq!(bridge_error_status("会话请求被拒绝 (HTTP 401)"), 401);
        assert_eq!(bridge_error_status("会话请求被拒绝 (HTTP 403)"), 403);
        assert_eq!(bridge_error_status("网络不可用：连接重置"), 500);
    }

    #[test]
    fn failed_native_creation_disconnects_every_admission() {
        use std::io::{BufRead, BufReader, Read, Write};
        let server = std::net::TcpListener::bind(("127.0.0.1", 0)).unwrap();
        let dir = std::env::temp_dir().join(format!(
            "rpv-create-{}-{}", std::process::id(), chrono::Utc::now().timestamp_micros()
        ));
        std::fs::create_dir(&dir).unwrap();
        let mut bridge = Bridge::parse(&format!(
            "http://127.0.0.1:{}/#{}", server.local_addr().unwrap().port(), "x".repeat(43)
        )).unwrap();
        bridge.source_directory = Some(dir.clone());
        let (tx, rx) = mpsc::channel();
        let worker = thread::spawn(move || {
            for _ in 0..9 {
                let (mut stream, _) = server.accept().unwrap();
                let mut input = BufReader::new(&stream);
                let mut headers = String::new();
                while !headers.ends_with("\r\n\r\n") {
                    assert_ne!(input.read_line(&mut headers).unwrap(), 0);
                }
                let len = headers.lines().find_map(|h| h.strip_prefix("Content-Length: ")).unwrap();
                let mut body = vec![0; len.parse().unwrap()];
                input.read_exact(&mut body).unwrap();
                let req: Value = serde_json::from_slice(&body).unwrap();
                write!(stream, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n{{}}").unwrap();
                tx.send(req).unwrap();
            }
        });
        // Go permits eight live handles. Force nine failures before MFStartup
        // and check the actual loopback disconnect, including its handle.
        for n in 0..9 {
            let handle = format!("admission-{n}");
            let info = serde_json::json!({"handle":handle,"iceServers":[]});
            let admission = Admission::new(bridge.clone(), &info).unwrap();
            let upload = crate::diagnostics::Upload::start(
                bridge.clone(), handle.clone(), String::new(), String::new()
            ).unwrap();
            let (display, dimensions) = mpsc::channel();
            display.send(Ok((1280,720,96))).unwrap();
            let mut manager = Manager::start(
                admission, info, "smooth".into(), false, false, upload, dimensions
            );
            assert_eq!(rx.recv_timeout(std::time::Duration::from_secs(5)).unwrap(),
                serde_json::json!({"action":"disconnect","handle":handle}));
            manager.owner.take().unwrap().join().unwrap();
            assert_eq!(*manager.shared.state.lock().unwrap(), Some((3, "服务器中转配置无效".into())));
        }
        worker.join().unwrap();
        for entry in std::fs::read_dir(&dir).unwrap() {
            std::fs::remove_file(entry.unwrap().path()).unwrap();
        }
        std::fs::remove_dir(dir).unwrap();
    }

    #[test]
    fn pixel_leases_reuse_two_slots_and_preserve_displayed_snapshots() {
        let pool = Default::default();
        let mut first = PixelLease::acquire(&pool, 16, 16);
        first.buffer.make_mut_bytes()[0] = 37;
        let original = first.buffer.as_bytes().as_ptr();
        first.recycle();
        let second = PixelLease::acquire(&pool, 16, 16);
        assert_ne!(original, second.buffer.as_bytes().as_ptr());
        second.recycle();
        let third = PixelLease::acquire(&pool, 16, 16);
        assert_eq!(original, third.buffer.as_bytes().as_ptr());
        let visible = third.buffer.clone();
        third.recycle();
        PixelLease::acquire(&pool, 1, 1).recycle();
        let mut recycled = PixelLease::acquire(&pool, 16, 16);
        recycled.buffer.make_mut_bytes()[0] = 99;
        assert_eq!(visible.as_bytes()[0], 37);
        assert_eq!(recycled.buffer.as_bytes()[0], 99);
    }
}

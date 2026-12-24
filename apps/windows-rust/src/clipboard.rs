use crate::viewer::Command;
use std::collections::VecDeque;
use std::ffi::c_void;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use std::sync::{Arc, Mutex, mpsc};
use std::thread::JoinHandle;
use std::time::Duration;
use windows::Win32::Foundation::{HANDLE, HGLOBAL, HWND, LPARAM, LRESULT, WPARAM};
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::UI::WindowsAndMessaging::{
    CreateWindowExW, DefWindowProcW, DestroyWindow, DispatchMessageW, GetMessageW, HWND_MESSAGE,
    MSG, PostMessageW, PostQuitMessage, RegisterClassW, TranslateMessage, WM_APP, WM_CLOSE,
    WM_DESTROY, WNDCLASSW,
};
use windows::core::PCWSTR;

const MAX_CLIPBOARD_UNITS: usize = 32768;
const WM_CLIPBOARDUPDATE: u32 = 0x031D;
const WM_CLIP_WAKE: u32 = WM_APP + 1;
const CF_UNICODETEXT: u32 = 13;
const CF_HDROP: u32 = 15;
const GMEM_MOVEABLE: u32 = 0x0002;

#[link(name = "user32")]
unsafe extern "system" {
    fn AddClipboardFormatListener(hwnd: HWND) -> i32;
    fn RemoveClipboardFormatListener(hwnd: HWND) -> i32;
    fn GetClipboardSequenceNumber() -> u32;
    fn OpenClipboard(hwnd_new_owner: HWND) -> i32;
    fn CloseClipboard() -> i32;
    fn EmptyClipboard() -> i32;
    fn GetClipboardData(u_format: u32) -> HANDLE;
    fn SetClipboardData(u_format: u32, h_mem: HANDLE) -> HANDLE;
    fn IsClipboardFormatAvailable(format: u32) -> i32;
    fn RegisterClipboardFormatW(lpsz_format: *const u16) -> u32;
    fn CountClipboardFormats() -> i32;
}

#[link(name = "kernel32")]
unsafe extern "system" {
    fn GlobalAlloc(u_flags: u32, dw_bytes: usize) -> HGLOBAL;
    fn GlobalLock(h_mem: HGLOBAL) -> *mut c_void;
    fn GlobalUnlock(h_mem: HGLOBAL) -> i32;
    fn GlobalSize(h_mem: HGLOBAL) -> usize;
    fn GlobalFree(h_mem: HGLOBAL) -> HGLOBAL;
}

pub fn sanitize_for_wire(text: &str) -> String {
    let mut out = String::with_capacity(text.len().min(MAX_CLIPBOARD_UNITS * 3));
    let mut units = 0usize;
    for ch in text.chars() {
        if ch == '\0' {
            continue;
        }
        let u = ch.len_utf16();
        if units + u > MAX_CLIPBOARD_UNITS {
            break;
        }
        out.push(ch);
        units += u;
    }
    out
}

pub fn normalize_crlf(text: &str) -> String {
    let mut out = String::with_capacity(text.len());
    let mut prev = '\0';
    for ch in text.chars() {
        if ch == '\n' && prev != '\r' {
            out.push('\r');
        }
        out.push(ch);
        prev = ch;
    }
    out
}

pub fn decide_outbound(
    has_files: bool,
    text: Option<&str>,
    format_count: u32,
    initial_scan: bool,
    had_synced_text: bool,
    last_local: Option<&str>,
    last_remote_written: Option<&str>,
) -> Option<String> {
    if has_files {
        // Never sync file drop lists or companion path text from Explorer/WeChat.
        return if !initial_scan && had_synced_text {
            Some(String::new())
        } else {
            None
        };
    }
    if let Some(raw) = text {
        let clean = sanitize_for_wire(raw);
        if clean.is_empty() {
            return if !initial_scan && had_synced_text {
                Some(String::new())
            } else {
                None
            };
        }
        if last_local == Some(clean.as_str()) || last_remote_written == Some(clean.as_str()) {
            return None;
        }
        return Some(clean);
    }
    if format_count == 0 && !initial_scan && had_synced_text {
        return Some(String::new());
    }
    None
}

fn wide_nul(s: &str) -> Vec<u16> {
    s.encode_utf16().chain(std::iter::once(0)).collect()
}

fn clipboard_has_files() -> bool {
    unsafe {
        if IsClipboardFormatAvailable(CF_HDROP) != 0 {
            return true;
        }
        const NAMES: [&str; 5] = [
            "Shell IDList Array",
            "FileGroupDescriptorW",
            "FileGroupDescriptor",
            "FileNameW",
            "FileName",
        ];
        for name in NAMES {
            let w = wide_nul(name);
            let fmt = RegisterClipboardFormatW(w.as_ptr());
            if fmt != 0 && IsClipboardFormatAvailable(fmt) != 0 {
                return true;
            }
        }
        false
    }
}

struct Snapshot {
    has_files: bool,
    format_count: u32,
    text: Option<String>,
    observed_seq: u32,
}

fn open_clipboard_retry(owner: HWND, attempts: usize) -> bool {
    for i in 0..attempts {
        if unsafe { OpenClipboard(owner) } != 0 {
            return true;
        }
        if i + 1 < attempts {
            std::thread::sleep(Duration::from_millis(5));
        }
    }
    false
}

fn read_clipboard_snapshot(owner: HWND, attempts: usize) -> Option<Snapshot> {
    if !open_clipboard_retry(owner, attempts) {
        return None;
    }
    let has_files = clipboard_has_files();
    let format_count = unsafe { CountClipboardFormats().max(0) as u32 };
    let mut text = None;
    if !has_files && unsafe { IsClipboardFormatAvailable(CF_UNICODETEXT) } != 0 {
        let data = unsafe { GetClipboardData(CF_UNICODETEXT) };
        if !data.is_invalid() && !data.0.is_null() {
            let h = HGLOBAL(data.0);
            let bytes = unsafe { GlobalSize(h) };
            let ptr = unsafe { GlobalLock(h) } as *const u16;
            if !ptr.is_null() {
                let max_units = bytes / 2;
                let slice = unsafe { std::slice::from_raw_parts(ptr, max_units) };
                let end = slice.iter().position(|&c| c == 0).unwrap_or(slice.len());
                text = Some(String::from_utf16_lossy(&slice[..end]));
                unsafe {
                    let _ = GlobalUnlock(h);
                }
            }
        }
    }
    let observed_seq = unsafe { GetClipboardSequenceNumber() };
    unsafe {
        let _ = CloseClipboard();
    }
    Some(Snapshot {
        has_files,
        format_count,
        text,
        observed_seq,
    })
}

fn write_clipboard_text(owner: HWND, text: &str) -> Result<u32, String> {
    if !open_clipboard_retry(owner, 6) {
        return Err("剪贴板被其他程序占用，请稍后重试".into());
    }
    if text.is_empty() {
        let ok = unsafe { EmptyClipboard() } != 0;
        let seq = unsafe { GetClipboardSequenceNumber() };
        unsafe {
            let _ = CloseClipboard();
        }
        return if ok {
            Ok(seq)
        } else {
            Err("清空剪贴板失败".into())
        };
    }

    let normalized = normalize_crlf(text);
    let wide: Vec<u16> = normalized.encode_utf16().chain(std::iter::once(0)).collect();
    let byte_len = wide.len() * 2;
    let h_mem = unsafe { GlobalAlloc(GMEM_MOVEABLE, byte_len) };
    if h_mem.0.is_null() {
        unsafe {
            let _ = CloseClipboard();
        }
        return Err("分配剪贴板内存失败".into());
    }
    let dst = unsafe { GlobalLock(h_mem) } as *mut u16;
    if dst.is_null() {
        unsafe {
            let _ = GlobalFree(h_mem);
            let _ = CloseClipboard();
        }
        return Err("锁定剪贴板内存失败".into());
    }
    unsafe {
        std::ptr::copy_nonoverlapping(wide.as_ptr(), dst, wide.len());
        let _ = GlobalUnlock(h_mem);
    }
    let empty_ok = unsafe { EmptyClipboard() } != 0;
    let set_ok = empty_ok && !unsafe { SetClipboardData(CF_UNICODETEXT, HANDLE(h_mem.0)) }.is_invalid();
    let seq = unsafe { GetClipboardSequenceNumber() };
    unsafe {
        let _ = CloseClipboard();
    }
    if !set_ok {
        unsafe {
            let _ = GlobalFree(h_mem);
        }
        return Err("写入剪贴板失败".into());
    }
    Ok(seq)
}

enum Work {
    SetRemote(String),
    MarkKnown(String),
    Stop,
}

#[derive(Default)]
struct SyncState {
    last_local: Option<String>,
    last_remote_written: Option<String>,
    had_synced_text: bool,
    last_seq: u32,
}

struct Shared {
    enabled: AtomicBool,
    closed: AtomicBool,
    last_seq: AtomicU32,
    hwnd: std::sync::atomic::AtomicIsize,
    state: Mutex<SyncState>,
    work: Mutex<VecDeque<Work>>,
    error_tx: mpsc::Sender<String>,
    viewer_tx: mpsc::Sender<Command>,
}

impl Shared {
    fn wake(&self) {
        let raw = self.hwnd.load(Ordering::Acquire);
        if raw != 0 {
            unsafe {
                let _ = PostMessageW(Some(HWND(raw as *mut c_void)), WM_CLIP_WAKE, WPARAM(0), LPARAM(0));
            }
        }
    }

    fn sync_local(&self, owner: HWND, initial_scan: bool, attempts: usize) {
        if self.closed.load(Ordering::Acquire) || !self.enabled.load(Ordering::Acquire) {
            return;
        }
        let Some(snap) = read_clipboard_snapshot(owner, attempts) else {
            return;
        };
        let decision = {
            let mut st = self.state.lock().expect("clipboard state mutex");
            if !initial_scan && snap.observed_seq == st.last_seq {
                return;
            }
            let out = decide_outbound(
                snap.has_files,
                snap.text.as_deref(),
                snap.format_count,
                initial_scan,
                st.had_synced_text,
                st.last_local.as_deref(),
                st.last_remote_written.as_deref(),
            );
            st.last_seq = snap.observed_seq;
            self.last_seq.store(snap.observed_seq, Ordering::Release);
            if let Some(ref value) = out {
                if value.is_empty() {
                    st.last_local = None;
                    st.last_remote_written = None;
                    st.had_synced_text = false;
                } else {
                    st.last_local = Some(value.clone());
                    st.last_remote_written = None;
                    st.had_synced_text = true;
                }
            } else if snap.has_files || snap.format_count == 0 {
                st.last_local = None;
                st.last_remote_written = None;
                st.had_synced_text = false;
            }
            out
        };
        if let Some(value) = decision {
            let _ = self.viewer_tx.send(Command::Clipboard(true, Some(value)));
        }
    }

    fn apply_remote(&self, owner: HWND, text: String) {
        if self.closed.load(Ordering::Acquire) || !self.enabled.load(Ordering::Acquire) {
            return;
        }
        let clean = sanitize_for_wire(&text);
        match write_clipboard_text(owner, &clean) {
            Ok(seq) => {
                let mut st = self.state.lock().expect("clipboard state mutex");
                st.last_seq = seq;
                self.last_seq.store(seq, Ordering::Release);
                if clean.is_empty() {
                    st.last_local = None;
                    st.last_remote_written = None;
                    st.had_synced_text = false;
                } else {
                    st.last_local = Some(clean.clone());
                    st.last_remote_written = Some(clean);
                    st.had_synced_text = false;
                }
            }
            Err(err) => {
                let _ = self.error_tx.send(err);
            }
        }
    }

    fn drain_work(&self, owner: HWND) -> bool {
        let mut stop = false;
        loop {
            let item = self.work.lock().expect("clipboard work mutex").pop_front();
            let Some(item) = item else { break };
            match item {
                Work::SetRemote(text) => self.apply_remote(owner, text),
                Work::MarkKnown(text) => {
                    let clean = sanitize_for_wire(&text);
                    let seq = unsafe { GetClipboardSequenceNumber() };
                    let mut st = self.state.lock().expect("clipboard state mutex");
                    st.last_seq = seq;
                    self.last_seq.store(seq, Ordering::Release);
                    if clean.is_empty() {
                        st.last_local = None;
                        st.last_remote_written = None;
                        st.had_synced_text = false;
                    } else {
                        st.last_local = Some(clean.clone());
                        st.last_remote_written = Some(clean);
                        st.had_synced_text = true;
                    }
                }
                Work::Stop => {
                    stop = true;
                    break;
                }
            }
        }
        stop
    }
}

thread_local! {
    static THREAD_SHARED: std::cell::RefCell<Option<Arc<Shared>>> = const { std::cell::RefCell::new(None) };
}

unsafe extern "system" fn wnd_proc(
    hwnd: HWND,
    msg: u32,
    wparam: WPARAM,
    lparam: LPARAM,
) -> LRESULT {
    match msg {
        WM_CLIPBOARDUPDATE => {
            THREAD_SHARED.with(|slot| {
                if let Some(shared) = slot.borrow().as_ref() {
                    shared.sync_local(hwnd, false, 3);
                }
            });
            LRESULT(0)
        }
        WM_CLIP_WAKE => {
            let mut should_close = false;
            THREAD_SHARED.with(|slot| {
                if let Some(shared) = slot.borrow().as_ref() {
                    should_close = shared.drain_work(hwnd);
                }
            });
            if should_close {
                unsafe {
                    let _ = DestroyWindow(hwnd);
                }
            }
            LRESULT(0)
        }
        WM_CLOSE => {
            unsafe {
                let _ = DestroyWindow(hwnd);
            }
            LRESULT(0)
        }
        WM_DESTROY => {
            unsafe {
                let _ = RemoveClipboardFormatListener(hwnd);
                PostQuitMessage(0);
            }
            LRESULT(0)
        }
        _ => unsafe { DefWindowProcW(hwnd, msg, wparam, lparam) },
    }
}

pub struct ClipboardSync {
    shared: Arc<Shared>,
    error_rx: mpsc::Receiver<String>,
    thread: Option<JoinHandle<()>>,
}

impl ClipboardSync {
    pub fn start(enabled: bool, viewer_tx: mpsc::Sender<Command>) -> Self {
        let (error_tx, error_rx) = mpsc::channel();
        let shared = Arc::new(Shared {
            enabled: AtomicBool::new(enabled),
            closed: AtomicBool::new(false),
            last_seq: AtomicU32::new(0),
            hwnd: std::sync::atomic::AtomicIsize::new(0),
            state: Mutex::new(SyncState::default()),
            work: Mutex::new(VecDeque::new()),
            error_tx,
            viewer_tx,
        });
        let thread_shared = shared.clone();
        let thread = std::thread::Builder::new()
            .name("clipboard-sync".into())
            .spawn(move || run_listener(thread_shared))
            .ok();
        Self {
            shared,
            error_rx,
            thread,
        }
    }

    pub fn set_enabled(&self, enabled: bool) {
        let was = self.shared.enabled.swap(enabled, Ordering::AcqRel);
        if enabled && !was {
            self.shared.wake();
            // Reset last_seq so the next flush picks up changes copied while paused.
            let mut st = self.shared.state.lock().expect("clipboard state mutex");
            st.last_seq = st.last_seq.wrapping_sub(1);
            self.shared.last_seq.store(st.last_seq, Ordering::Release);
        }
    }

    pub fn set_remote(&self, text: String) {
        self.shared
            .work
            .lock()
            .expect("clipboard work mutex")
            .push_back(Work::SetRemote(text));
        self.shared.wake();
    }

    pub fn mark_known(&self, text: String) {
        self.shared
            .work
            .lock()
            .expect("clipboard work mutex")
            .push_back(Work::MarkKnown(text));
        self.shared.wake();
    }

    // Fast path (~10 ns when sequence unchanged). When local copy happened right before
    // Alt+Tab + Ctrl+V, push the clipboard update to viewer_tx BEFORE the paste key event.
    pub fn flush_before_paste(&self) {
        if self.shared.closed.load(Ordering::Acquire) || !self.shared.enabled.load(Ordering::Acquire)
        {
            return;
        }
        let seq = unsafe { GetClipboardSequenceNumber() };
        if seq == self.shared.last_seq.load(Ordering::Acquire) {
            return;
        }
        let raw = self.shared.hwnd.load(Ordering::Acquire);
        let owner = if raw != 0 {
            HWND(raw as *mut c_void)
        } else {
            HWND::default()
        };
        self.shared.sync_local(owner, false, 1);
    }

    pub fn take_errors(&self) -> Vec<String> {
        let mut errors = Vec::new();
        while let Ok(err) = self.error_rx.try_recv() {
            errors.push(err);
        }
        errors
    }

    pub fn stop(&mut self) {
        self.shared.closed.store(true, Ordering::Release);
        self.shared
            .work
            .lock()
            .expect("clipboard work mutex")
            .push_back(Work::Stop);
        self.shared.wake();
        if let Some(handle) = self.thread.take() {
            let _ = handle.join();
        }
    }
}

impl Drop for ClipboardSync {
    fn drop(&mut self) {
        self.stop();
    }
}

fn run_listener(shared: Arc<Shared>) {
    THREAD_SHARED.with(|slot| {
        *slot.borrow_mut() = Some(shared.clone());
    });
    let class_name = wide_nul("VeloDeskClipboardListener");
    let hinstance = unsafe { GetModuleHandleW(None) }.ok();
    let wc = WNDCLASSW {
        lpfnWndProc: Some(wnd_proc),
        hInstance: hinstance.unwrap_or_default().into(),
        lpszClassName: PCWSTR(class_name.as_ptr()),
        ..Default::default()
    };
    unsafe {
        let _ = RegisterClassW(&wc);
    }
    let hwnd = unsafe {
        CreateWindowExW(
            Default::default(),
            PCWSTR(class_name.as_ptr()),
            PCWSTR(class_name.as_ptr()),
            Default::default(),
            0,
            0,
            0,
            0,
            Some(HWND_MESSAGE),
            None,
            hinstance.map(Into::into),
            None,
        )
    };
    let Ok(hwnd) = hwnd else {
        // Fallback: initial scan without listener window (flush_before_paste still catches copies).
        shared.sync_local(HWND::default(), true, 3);
        while !shared.closed.load(Ordering::Acquire) {
            if shared.drain_work(HWND::default()) {
                break;
            }
            std::thread::sleep(Duration::from_millis(50));
        }
        THREAD_SHARED.with(|slot| {
            *slot.borrow_mut() = None;
        });
        return;
    };
    shared.hwnd.store(hwnd.0 as isize, Ordering::Release);
    let listened = unsafe { AddClipboardFormatListener(hwnd) } != 0;
    shared.sync_local(hwnd, true, 3);
    if !shared.drain_work(hwnd) {
        if listened {
            let mut msg = MSG::default();
            while unsafe { GetMessageW(&mut msg, None, 0, 0) }.as_bool() {
                unsafe {
                    let _ = TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }
        } else {
            while !shared.closed.load(Ordering::Acquire) {
                shared.sync_local(hwnd, false, 1);
                if shared.drain_work(hwnd) {
                    break;
                }
                std::thread::sleep(Duration::from_millis(50));
            }
            unsafe {
                let _ = DestroyWindow(hwnd);
            }
        }
    } else {
        unsafe {
            let _ = DestroyWindow(hwnd);
        }
    }
    shared.hwnd.store(0, Ordering::Release);
    THREAD_SHARED.with(|slot| {
        *slot.borrow_mut() = None;
    });
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sanitize_strips_nul_and_truncates_on_utf16_boundary() {
        assert_eq!(sanitize_for_wire("你好\0世界🧪"), "你好世界🧪");
        let mut s = "a".repeat(MAX_CLIPBOARD_UNITS - 1);
        s.push('🧪'); // 2 UTF-16 code units; must not be split or overflow
        let out = sanitize_for_wire(&s);
        assert_eq!(out.encode_utf16().count(), MAX_CLIPBOARD_UNITS - 1);
        assert!(!out.contains('🧪'));
        assert!(!out.contains("...[已截断]..."));
    }

    #[test]
    fn normalize_crlf_converts_bare_lf_only() {
        assert_eq!(normalize_crlf("a\nb\r\nc\n"), "a\r\nb\r\nc\r\n");
        assert_eq!(normalize_crlf("win\r\nline"), "win\r\nline");
        assert_eq!(normalize_crlf(""), "");
    }

    #[test]
    fn decide_outbound_blocks_files_and_prevents_echo() {
        // Initial scan with files must not wipe the remote clipboard.
        assert_eq!(
            decide_outbound(true, Some("C:\\secret.docx"), 5, true, false, None, None),
            None
        );
        // Copying a file after previously syncing text sends an explicit clear frame.
        assert_eq!(
            decide_outbound(true, Some("C:\\secret.docx"), 5, false, true, Some("old"), None),
            Some(String::new())
        );
        // Copying a file when no text was synced emits nothing.
        assert_eq!(
            decide_outbound(true, None, 3, false, false, None, None),
            None
        );
        // Normal bidirectional text sync and echo suppression.
        assert_eq!(
            decide_outbound(false, Some("hello\n中文"), 2, false, false, None, None),
            Some("hello\n中文".to_string())
        );
        assert_eq!(
            decide_outbound(false, Some("hello\n中文"), 2, false, true, Some("hello\n中文"), None),
            None
        );
        assert_eq!(
            decide_outbound(false, Some("from_remote"), 2, false, false, None, Some("from_remote")),
            None
        );
        // Empty clipboard clears previously synced text.
        assert_eq!(
            decide_outbound(false, None, 0, false, true, Some("old"), None),
            Some(String::new())
        );
    }
}

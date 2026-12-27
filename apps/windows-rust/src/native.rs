use raw_window_handle::{HasWindowHandle, RawWindowHandle};
use serde::{Deserialize, Serialize};
use slint::{ComponentHandle, winit_030::WinitWindowAccessor};
use std::path::Path;
use windows::{
    Win32::{
        Foundation::{HWND, LPARAM, RECT, WPARAM},
        Graphics::{
            Dwm::{
                DWMWA_BORDER_COLOR, DWMWA_CAPTION_COLOR, DWMWA_TEXT_COLOR, DwmSetWindowAttribute,
            },
            Gdi::*,
        },
        System::LibraryLoader::GetModuleHandleW,
        UI::WindowsAndMessaging::*,
    },
    core::PCWSTR,
};
#[repr(C)]
#[derive(Clone, Copy, Default)]
struct WinPoint {
    x: i32,
    y: i32,
}
#[repr(C)]
#[derive(Clone, Copy)]
struct WinPointerInfo {
    pointer_type: u32,
    pointer_id: u32,
    frame_id: u32,
    pointer_flags: u32,
    source_device: isize,
    hwnd_target: isize,
    pt_pixel_location: WinPoint,
    pt_himetric_location: WinPoint,
    pt_pixel_location_raw: WinPoint,
    pt_himetric_location_raw: WinPoint,
    dw_time: u32,
    history_count: u32,
    input_data: i32,
    dw_key_states: u32,
    performance_count: u64,
    button_change_type: i32,
}
const _: () = assert!(std::mem::size_of::<WinPointerInfo>() == 96);
const _: () = assert!(std::mem::offset_of!(WinPointerInfo, pt_pixel_location) == 32);

#[repr(C)]
struct WinNcCalcSizeParams {
    rgrc: [RECT; 3],
    lppos: *mut std::ffi::c_void,
}
#[repr(C)]
struct WinMargins {
    cx_left_width: i32,
    cx_right_width: i32,
    cy_top_height: i32,
    cy_bottom_height: i32,
}
#[link(name = "dwmapi")]
unsafe extern "system" {
    fn DwmExtendFrameIntoClientArea(hwnd: HWND, margins: *const WinMargins) -> i32;
}
#[link(name = "user32")]
unsafe extern "system" {
    fn PrintWindow(hwnd: HWND, hdc: HDC, flags: u32) -> i32;
    fn SetProcessDpiAwarenessContext(value: isize) -> i32;
    fn GetDpiForWindow(hwnd: HWND) -> u32;
    fn GetPointerType(pointer_id: u32, pointer_type: *mut u32) -> i32;
    fn GetPointerInfo(pointer_id: u32, pointer_info: *mut WinPointerInfo) -> i32;
    fn ScreenToClient(hwnd: HWND, point: *mut WinPoint) -> i32;
    fn ClientToScreen(hwnd: HWND, point: *mut WinPoint) -> i32;
    fn GetSystemMetrics(index: i32) -> i32;
    fn IsZoomed(hwnd: HWND) -> i32;
    fn ReleaseCapture() -> i32;
    #[link_name = "CreateIconIndirect"]
    fn CreateIconIndirectRaw(info: *const RawIconInfo) -> isize;
    #[link_name = "DestroyIcon"]
    fn DestroyIconRaw(icon: isize) -> i32;
    #[link_name = "SetCursor"]
    fn SetCursorRaw(cursor: isize) -> isize;
    #[link_name = "GetForegroundWindow"]
    fn GetForegroundWindowRaw() -> isize;
    #[link_name = "GetClassNameW"]
    fn GetClassNameWRaw(hwnd: isize, class_name: *mut u16, max_count: i32) -> i32;
    #[link_name = "GetWindowThreadProcessId"]
    fn GetWindowThreadProcessIdRaw(hwnd: isize, process_id: *mut u32) -> u32;
}
#[link(name = "gdi32")]
unsafe extern "system" {
    #[link_name = "CreateDIBSection"]
    fn CreateDIBSectionRaw(
        hdc: isize,
        info: *const RawBitmapInfo,
        usage: u32,
        bits: *mut *mut std::ffi::c_void,
        section: isize,
        offset: u32,
    ) -> isize;
    #[link_name = "CreateBitmap"]
    fn CreateBitmapRaw(
        width: i32,
        height: i32,
        planes: u32,
        bits_per_pixel: u32,
        bits: *const std::ffi::c_void,
    ) -> isize;
    #[link_name = "DeleteObject"]
    fn DeleteObjectRaw(object: isize) -> i32;
}
#[link(name = "kernel32")]
unsafe extern "system" {
    #[link_name = "OpenProcess"]
    fn OpenProcessRaw(desired_access: u32, inherit_handle: i32, process_id: u32) -> isize;
    #[link_name = "QueryFullProcessImageNameW"]
    fn QueryFullProcessImageNameWRaw(
        process: isize,
        flags: u32,
        buffer: *mut u16,
        size: *mut u32,
    ) -> i32;
    #[link_name = "CloseHandle"]
    fn CloseHandleRaw(handle: isize) -> i32;
}
#[link(name = "ole32")]
unsafe extern "system" {
    #[link_name = "RoInitialize"]
    fn RoInitializeRaw(init_type: u32) -> i32;
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct RawBitmapInfoHeader {
    size: u32,
    width: i32,
    height: i32,
    planes: u16,
    bit_count: u16,
    compression: u32,
    image_size: u32,
    x_pels_per_meter: i32,
    y_pels_per_meter: i32,
    colors_used: u32,
    colors_important: u32,
}
#[repr(C)]
#[derive(Clone, Copy, Default)]
struct RawBitmapInfo {
    header: RawBitmapInfoHeader,
    colors: [u32; 3],
}
#[repr(C)]
struct RawIconInfo {
    icon: i32,
    x_hotspot: u32,
    y_hotspot: u32,
    mask: isize,
    color: isize,
}

pub fn enable_per_monitor_dpi() {
    // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = (DPI_AWARENESS_CONTEXT)-4
    unsafe {
        let _ = SetProcessDpiAwarenessContext(-4isize);
    }
}

pub fn has_integrated_touch() -> bool {
    // SM_DIGITIZER = 94; NID_INTEGRATED_TOUCH = 0x01, NID_EXTERNAL_TOUCH = 0x02
    unsafe { (GetSystemMetrics(94) & 0x03) != 0 }
}

pub fn client_origin_and_scale(hwnd: HWND) -> Option<(f64, f64, f64)> {
    let mut pt = WinPoint { x: 0, y: 0 };
    if unsafe { ClientToScreen(hwnd, &mut pt) } == 0 {
        return None;
    }
    let dpi = unsafe { GetDpiForWindow(hwnd) };
    let scale = if dpi >= 48 { dpi as f64 / 96.0 } else { 1.0 };
    Some((pt.x as f64, pt.y as f64, scale))
}
#[link(name = "winmm")]
unsafe extern "system" {
    fn timeBeginPeriod(u_period: u32) -> u32;
    fn timeEndPeriod(u_period: u32) -> u32;
}
#[link(name = "imm32")]
unsafe extern "system" {
    fn ImmAssociateContextEx(hwnd: HWND, himc: isize, flags: u32) -> i32;
}
pub struct HighResTimer(bool);
impl HighResTimer {
    pub fn new() -> Self {
        Self(unsafe { timeBeginPeriod(1) == 0 })
    }
}
impl Drop for HighResTimer {
    fn drop(&mut self) {
        if self.0 {
            unsafe {
                timeEndPeriod(1);
            }
        }
    }
}
pub fn is_touch_synthesized_mouse() -> bool {
    // MSDN MI_WP_SIGNATURE (0xFF515700) marks mouse messages synthesized from touch/pen input.
    unsafe { ((GetMessageExtraInfo().0 as usize) & 0xFFFF_FF00) == 0xFF51_5700 }
}
pub fn set_ime_enabled(hwnd: HWND, enabled: bool) {
    unsafe {
        // IACE_DEFAULT (0x0010) restores the default IME context; 0 detaches IME cleanly.
        let _ = ImmAssociateContextEx(hwnd, 0, if enabled { 0x0010 } else { 0 });
    }
}
pub fn touch_keyboard(hwnd: HWND) -> windows::core::Result<windows::UI::ViewManagement::InputPane> {
    use windows::{UI::ViewManagement::InputPane, Win32::System::WinRT::IInputPaneInterop};
    const RO_INIT_SINGLETHREADED: u32 = 2;
    const RPC_E_CHANGED_MODE: i32 = -0x7FF_EFEFA;
    // The Slint/winit UI thread is already an apartment.  Request an STA for
    // WinRT and accept an existing apartment with a different model instead
    // of poisoning the UI thread with a second initialization attempt.
    let hr = unsafe { RoInitializeRaw(RO_INIT_SINGLETHREADED) };
    if hr < 0 && hr != RPC_E_CHANGED_MODE {
        return Err(windows::core::Error::from_hresult(windows::core::HRESULT(hr)));
    }
    let interop = windows::core::factory::<InputPane, IInputPaneInterop>()?;
    unsafe { interop.GetForWindow(hwnd) }
}
pub fn is_foreground_window(hwnd: HWND) -> bool {
    unsafe { GetForegroundWindowRaw() == hwnd.0 as isize }
}
pub fn is_touch_keyboard_focus_window() -> bool {
    let hwnd = unsafe { GetForegroundWindowRaw() };
    if hwnd == 0 {
        return false;
    }
    let mut class_name = [0u16; 128];
    let class_len = unsafe { GetClassNameWRaw(hwnd, class_name.as_mut_ptr(), class_name.len() as i32) };
    let class_name = String::from_utf16_lossy(&class_name[..class_len.max(0) as usize]);
    let class_match = matches!(
        class_name.as_str(),
        "IPTip_Main_Window" | "ApplicationFrameWindow" | "TextInputHost" | "Windows.UI.Core.CoreWindow"
    ) || class_name.contains("InputHost");
    let mut process_id = 0u32;
    let process_match = if unsafe { GetWindowThreadProcessIdRaw(hwnd, &mut process_id) } != 0 {
        let process = unsafe { OpenProcessRaw(0x1000, 0, process_id) };
        if process == 0 {
            false
        } else {
            let mut path = [0u16; 512];
            let mut path_len = path.len() as u32;
            let ok = unsafe { QueryFullProcessImageNameWRaw(process, 0, path.as_mut_ptr(), &mut path_len) } != 0;
            unsafe { CloseHandleRaw(process); }
            if ok {
                let path = String::from_utf16_lossy(&path[..path_len as usize]);
                matches!(
                    path.rsplit(['\\', '/']).next(),
                    Some(name) if name.eq_ignore_ascii_case("TextInputHost.exe") || name.eq_ignore_ascii_case("TabTip.exe")
                )
            } else {
                false
            }
        }
    } else {
        false
    };
    class_match || process_match
}

struct HCursorKey {
    width: u32,
    height: u32,
    hot_x: u32,
    hot_y: u32,
    scale_bits: u64,
    bgra: Vec<u8>,
}
impl PartialEq for HCursorKey {
    fn eq(&self, other: &Self) -> bool {
        self.width == other.width
            && self.height == other.height
            && self.hot_x == other.hot_x
            && self.hot_y == other.hot_y
            && self.scale_bits == other.scale_bits
            && self.bgra == other.bgra
    }
}
impl Eq for HCursorKey {}
struct HCursorEntry {
    key: HCursorKey,
    handle: isize,
}
struct HCursorCache {
    entries: std::collections::VecDeque<HCursorEntry>,
}
impl Drop for HCursorCache {
    fn drop(&mut self) {
        for entry in self.entries.drain(..) {
            unsafe { DestroyIconRaw(entry.handle); }
        }
    }
}
static HCURSOR_CACHE: std::sync::OnceLock<std::sync::Mutex<HCursorCache>> = std::sync::OnceLock::new();
fn hcursor_cache() -> &'static std::sync::Mutex<HCursorCache> {
    HCURSOR_CACHE.get_or_init(|| std::sync::Mutex::new(HCursorCache { entries: std::collections::VecDeque::new() }))
}
fn premultiplied_pixel(bgra: &[u8]) -> [u8; 4] {
    let alpha = bgra[3] as u32;
    if alpha == 0 {
        return [0, 0, 0, 0];
    }
    let straight = bgra[..3].iter().any(|&channel| channel as u32 > alpha);
    if straight {
        [
            ((bgra[0] as u32 * alpha + 127) / 255) as u8,
            ((bgra[1] as u32 * alpha + 127) / 255) as u8,
            ((bgra[2] as u32 * alpha + 127) / 255) as u8,
            bgra[3],
        ]
    } else {
        [bgra[0], bgra[1], bgra[2], bgra[3]]
    }
}
fn build_hcursor(
    width: u32,
    height: u32,
    hot_x: u32,
    hot_y: u32,
    bgra: &[u8],
    target_scale: f64,
) -> Option<isize> {
    if width == 0 || height == 0 || width > 256 || height > 256 || bgra.len() != (width * height * 4) as usize {
        return None;
    }
    let target_scale = target_scale.clamp(0.25, 8.0);
    let scaled_width = ((width as f64 * target_scale).round() as u32).clamp(1, 256);
    let scaled_height = ((height as f64 * target_scale).round() as u32).clamp(1, 256);
    let scaled_hot_x = ((hot_x as f64 * target_scale).round() as u32).min(scaled_width - 1);
    let scaled_hot_y = ((hot_y as f64 * target_scale).round() as u32).min(scaled_height - 1);
    let mut pixels = vec![0u8; (scaled_width * scaled_height * 4) as usize];
    for y in 0..scaled_height {
        let source_y = ((y as f64 / target_scale).floor() as u32).min(height - 1);
        for x in 0..scaled_width {
            let source_x = ((x as f64 / target_scale).floor() as u32).min(width - 1);
            let source = &bgra[((source_y * width + source_x) * 4) as usize..][..4];
            let destination = ((y * scaled_width + x) * 4) as usize;
            pixels[destination..destination + 4].copy_from_slice(&premultiplied_pixel(source));
        }
    }
    let info = RawBitmapInfo {
        header: RawBitmapInfoHeader {
            size: std::mem::size_of::<RawBitmapInfoHeader>() as u32,
            width: scaled_width as i32,
            height: -(scaled_height as i32),
            planes: 1,
            bit_count: 32,
            compression: 0,
            image_size: 0,
            x_pels_per_meter: 0,
            y_pels_per_meter: 0,
            colors_used: 0,
            colors_important: 0,
        },
        colors: [0; 3],
    };
    let mut bits = std::ptr::null_mut();
    let color = unsafe { CreateDIBSectionRaw(0, &info, 0, &mut bits, 0, 0) };
    if color == 0 || bits.is_null() {
        return None;
    }
    unsafe { std::ptr::copy_nonoverlapping(pixels.as_ptr(), bits.cast::<u8>(), pixels.len()); }
    let mask = unsafe { CreateBitmapRaw(scaled_width as i32, scaled_height as i32, 1, 1, std::ptr::null()) };
    if mask == 0 {
        unsafe { DeleteObjectRaw(color); }
        return None;
    }
    let icon_info = RawIconInfo {
        icon: 0,
        x_hotspot: scaled_hot_x,
        y_hotspot: scaled_hot_y,
        mask,
        color,
    };
    let cursor = unsafe { CreateIconIndirectRaw(&icon_info) };
    unsafe {
        DeleteObjectRaw(color);
        DeleteObjectRaw(mask);
    }
    (cursor != 0).then_some(cursor)
}
pub fn create_hcursor_from_premultiplied_bgra(
    width: u32,
    height: u32,
    hot_x: u32,
    hot_y: u32,
    bgra: &[u8],
    target_scale: f64,
) -> Option<isize> {
    let key = HCursorKey {
        width,
        height,
        hot_x,
        hot_y,
        scale_bits: target_scale.to_bits(),
        bgra: bgra.to_vec(),
    };
    if let Ok(mut cache) = hcursor_cache().lock() {
        if let Some(index) = cache.entries.iter().position(|entry| entry.key == key) {
            let entry = cache.entries.remove(index).expect("cursor cache entry");
            let handle = entry.handle;
            cache.entries.push_front(entry);
            return Some(handle);
        }
    }
    let handle = build_hcursor(width, height, hot_x, hot_y, bgra, target_scale)?;
    let Ok(mut cache) = hcursor_cache().lock() else {
        unsafe { DestroyIconRaw(handle); }
        return None;
    };
    if let Some(index) = cache.entries.iter().position(|entry| entry.key == key) {
        let entry = cache.entries.remove(index).expect("cursor cache entry");
        unsafe { DestroyIconRaw(handle); }
        let handle = entry.handle;
        cache.entries.push_front(entry);
        return Some(handle);
    }
    cache.entries.push_front(HCursorEntry { key, handle });
    while cache.entries.len() > 64 {
        if let Some(entry) = cache.entries.pop_back() {
            unsafe { DestroyIconRaw(entry.handle); }
        }
    }
    Some(handle)
}
static WINDOW_CUSTOM_CURSORS: std::sync::OnceLock<std::sync::Mutex<std::collections::HashMap<isize, isize>>> = std::sync::OnceLock::new();
fn window_custom_cursors() -> &'static std::sync::Mutex<std::collections::HashMap<isize, isize>> {
    WINDOW_CUSTOM_CURSORS.get_or_init(|| std::sync::Mutex::new(std::collections::HashMap::new()))
}
pub fn set_window_custom_cursor(hwnd: HWND, cursor: Option<isize>) {
    let key = hwnd.0 as isize;
    if let Ok(mut cursors) = window_custom_cursors().lock() {
        match cursor.filter(|handle| *handle != 0) {
            Some(handle) => { cursors.insert(key, handle); }
            None => { cursors.remove(&key); }
        }
    }
    if let Some(handle) = cursor.filter(|handle| *handle != 0) {
        unsafe { SetCursorRaw(handle); }
    }
}
fn window_custom_cursor(hwnd: HWND) -> Option<isize> {
    window_custom_cursors().lock().ok()?.get(&(hwnd.0 as isize)).copied()
}
pub const FLAG_POINTER_CANCEL: u8 = 1 << 0;
pub const FLAG_APP_DEACTIVATE: u8 = 1 << 1;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum NativeTouchPhase {
    Started,
    Moved,
    Ended,
    Cancelled,
}

#[derive(Clone, Copy, Debug)]
pub struct NativeTouchEvent {
    pub id: u64,
    pub phase: NativeTouchPhase,
    pub phys_x: f64,
    pub phys_y: f64,
    pub scale: f64,
}

pub type NativeTouchQueue =
    std::sync::Arc<std::sync::Mutex<std::collections::VecDeque<NativeTouchEvent>>>;
pub type NativeTouchWake = std::sync::Arc<dyn Fn() + Send + Sync>;

static NEXT_CANCEL_HOOK_GEN: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(1);
struct CancelHookEntry {
    prev_wndproc: isize,
    cancel_flags: std::sync::Arc<std::sync::atomic::AtomicU8>,
    touch_queue: NativeTouchQueue,
    touch_wake: Option<NativeTouchWake>,
    active_touch_ids: std::collections::HashSet<u32>,
    generation: u64,
    detached: bool,
    custom_frame: bool,
}
static CANCEL_HOOKS: std::sync::OnceLock<
    std::sync::Mutex<std::collections::HashMap<isize, CancelHookEntry>>,
> = std::sync::OnceLock::new();
fn cancel_hooks() -> &'static std::sync::Mutex<std::collections::HashMap<isize, CancelHookEntry>> {
    CANCEL_HOOKS.get_or_init(|| std::sync::Mutex::new(std::collections::HashMap::new()))
}
unsafe extern "system" fn pointer_cancel_wndproc(
    hwnd: HWND,
    msg: u32,
    wparam: WPARAM,
    lparam: LPARAM,
) -> windows::Win32::Foundation::LRESULT {
    const WM_POINTERUPDATE_MSG: u32 = 0x0245;
    const WM_POINTERDOWN_MSG: u32 = 0x0246;
    const WM_POINTERUP_MSG: u32 = 0x0247;
    const WM_POINTERCAPTURECHANGED_MSG: u32 = 0x024C;
    const WM_CANCELMODE_MSG: u32 = 0x001F;
    const WM_ACTIVATEAPP_MSG: u32 = 0x001C;
    const WM_SETCURSOR_MSG: u32 = 0x0020;
    const WM_NCCALCSIZE_MSG: u32 = 0x0083;
    const WM_NCHITTEST_MSG: u32 = 0x0084;
    const WM_NCDESTROY_MSG: u32 = 0x0082;
    const PT_TOUCH: u32 = 2;
    const POINTER_FLAG_CANCELED: u32 = 0x0000_8000;

    let key = hwnd.0 as isize;
    if msg == WM_SETCURSOR_MSG && (lparam.0 as u16) == 1 {
        if let Some(cursor) = window_custom_cursor(hwnd) {
            unsafe { SetCursorRaw(cursor); }
            return windows::Win32::Foundation::LRESULT(1);
        }
    }
    if msg == WM_NCDESTROY_MSG {
        if let Ok(mut cursors) = window_custom_cursors().lock() {
            cursors.remove(&key);
        }
    }
    if msg == WM_NCCALCSIZE_MSG || msg == WM_NCHITTEST_MSG {
        let custom_frame = cancel_hooks()
            .lock()
            .ok()
            .and_then(|map| map.get(&key).map(|e| !e.detached && e.custom_frame))
            .unwrap_or(false);
        if custom_frame {
            let style = unsafe { GetWindowLongW(hwnd, GWL_STYLE) } as u32;
            let has_caption = (style & WS_CAPTION.0) != 0;
            if has_caption && msg == WM_NCCALCSIZE_MSG && wparam.0 != 0 && lparam.0 != 0 {
                if unsafe { IsZoomed(hwnd) } != 0 {
                    let monitor = unsafe { MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) };
                    let mut info = MONITORINFO {
                        cbSize: std::mem::size_of::<MONITORINFO>() as u32,
                        ..Default::default()
                    };
                    if unsafe { GetMonitorInfoW(monitor, &mut info) }.as_bool() {
                        let params = unsafe { &mut *(lparam.0 as *mut WinNcCalcSizeParams) };
                        params.rgrc[0] = info.rcWork;
                    }
                }
                return windows::Win32::Foundation::LRESULT(0);
            }
            if has_caption && msg == WM_NCHITTEST_MSG && unsafe { IsZoomed(hwnd) } == 0 {
                let mut rect = RECT::default();
                if unsafe { GetWindowRect(hwnd, &mut rect) }.is_ok() {
                    let x = (lparam.0 as i16) as i32;
                    let y = ((lparam.0 >> 16) as i16) as i32;
                    let dpi = unsafe { GetDpiForWindow(hwnd) };
                    let scale = if dpi >= 48 { dpi as f64 / 96.0 } else { 1.0 };
                    let b = (6.0 * scale).round() as i32;
                    let left = x < rect.left + b;
                    let right = x >= rect.right - b;
                    let top = y < rect.top + b;
                    let bottom = y >= rect.bottom - b;
                    let hit = match (top, bottom, left, right) {
                        (true, _, true, _) => 13isize,  // HTTOPLEFT
                        (true, _, _, true) => 14isize,  // HTTOPRIGHT
                        (_, true, true, _) => 16isize,  // HTBOTTOMLEFT
                        (_, true, _, true) => 17isize,  // HTBOTTOMRIGHT
                        (_, _, true, _) => 10isize,     // HTLEFT
                        (_, _, _, true) => 11isize,     // HTRIGHT
                        (true, _, _, _) => 12isize,     // HTTOP
                        (_, true, _, _) => 15isize,     // HTBOTTOM
                        _ => 0isize,
                    };
                    if hit != 0 {
                        return windows::Win32::Foundation::LRESULT(hit);
                    }
                }
            }
        }
    }
    if msg == WM_POINTERDOWN_MSG || msg == WM_POINTERUPDATE_MSG || msg == WM_POINTERUP_MSG {
        let pointer_id = (wparam.0 & 0xFFFF) as u32;
        let mut ptype = 0u32;
        if unsafe { GetPointerType(pointer_id, &mut ptype) } != 0 && ptype == PT_TOUCH {
            let mut info = std::mem::MaybeUninit::<WinPointerInfo>::zeroed();
            if unsafe { GetPointerInfo(pointer_id, info.as_mut_ptr()) } != 0 {
                let info = unsafe { info.assume_init() };
                let mut pt = info.pt_pixel_location;
                if unsafe { ScreenToClient(hwnd, &mut pt) } != 0 {
                    let dpi = unsafe { GetDpiForWindow(hwnd) };
                    let scale = if dpi >= 48 { dpi as f64 / 96.0 } else { 1.0 };
                    let phase = if (info.pointer_flags & POINTER_FLAG_CANCELED) != 0 {
                        NativeTouchPhase::Cancelled
                    } else if msg == WM_POINTERDOWN_MSG {
                        NativeTouchPhase::Started
                    } else if msg == WM_POINTERUP_MSG {
                        NativeTouchPhase::Ended
                    } else {
                        NativeTouchPhase::Moved
                    };
                    let wake = if let Ok(mut map) = cancel_hooks().lock() {
                        if let Some(entry) = map.get_mut(&key) {
                            if !entry.detached {
                                match phase {
                                    NativeTouchPhase::Started | NativeTouchPhase::Moved => {
                                        entry.active_touch_ids.insert(pointer_id);
                                    }
                                    NativeTouchPhase::Ended | NativeTouchPhase::Cancelled => {
                                        entry.active_touch_ids.remove(&pointer_id);
                                    }
                                }
                                if let Ok(mut q) = entry.touch_queue.lock() {
                                    if q.len() < 256 {
                                        q.push_back(NativeTouchEvent {
                                            id: pointer_id as u64,
                                            phase,
                                            phys_x: pt.x as f64,
                                            phys_y: pt.y as f64,
                                            scale,
                                        });
                                    }
                                }
                                entry.touch_wake.clone()
                            } else {
                                None
                            }
                        } else {
                            None
                        }
                    } else {
                        None
                    };
                    if let Some(wake) = wake {
                        wake();
                    }
                    // Consume PT_TOUCH so winit's ptHimetricLocation conversion and
                    // legacy synthesized mouse messages never run for this touch contact.
                    return windows::Win32::Foundation::LRESULT(0);
                }
            }
        }
    } else if msg == WM_POINTERCAPTURECHANGED_MSG {
        let pointer_id = (wparam.0 & 0xFFFF) as u32;
        let mut ptype = 0u32;
        let is_touch = unsafe { GetPointerType(pointer_id, &mut ptype) } != 0 && ptype == PT_TOUCH;
        let wake = if let Ok(mut map) = cancel_hooks().lock() {
            if let Some(entry) = map.get_mut(&key) {
                if !entry.detached && (entry.active_touch_ids.remove(&pointer_id) || is_touch) {
                    let dpi = unsafe { GetDpiForWindow(hwnd) };
                    let scale = if dpi >= 48 { dpi as f64 / 96.0 } else { 1.0 };
                    if let Ok(mut q) = entry.touch_queue.lock() {
                        q.push_back(NativeTouchEvent {
                            id: pointer_id as u64,
                            phase: NativeTouchPhase::Cancelled,
                            phys_x: 0.0,
                            phys_y: 0.0,
                            scale,
                        });
                    }
                    entry.touch_wake.clone()
                } else {
                    None
                }
            } else {
                None
            }
        } else {
            None
        };
        if let Some(wake) = wake {
            wake();
        }
    }

    let (prev, flags) = if msg == WM_NCDESTROY_MSG {
        match cancel_hooks().lock() {
            Ok(mut map) => match map.remove(&key) {
                Some(entry) => (entry.prev_wndproc, None),
                None => (0, None),
            },
            Err(_) => (0, None),
        }
    } else {
        match cancel_hooks().lock() {
            Ok(map) => match map.get(&key) {
                Some(entry) => (
                    entry.prev_wndproc,
                    if entry.detached {
                        None
                    } else {
                        Some(entry.cancel_flags.clone())
                    },
                ),
                None => (0, None),
            },
            Err(_) => (0, None),
        }
    };
    if msg == WM_NCDESTROY_MSG && prev != 0 {
        let new_proc = pointer_cancel_wndproc as *const () as usize as isize;
        let current = unsafe { GetWindowLongPtrW(hwnd, GWLP_WNDPROC) };
        if current == new_proc {
            unsafe {
                let _ = SetWindowLongPtrW(hwnd, GWLP_WNDPROC, prev);
            }
        }
    } else if let Some(flags) = flags {
        let bits = match msg {
            WM_CANCELMODE_MSG => FLAG_POINTER_CANCEL,
            WM_ACTIVATEAPP_MSG if wparam.0 == 0 => FLAG_APP_DEACTIVATE,
            _ => 0,
        };
        if bits != 0 {
            flags.fetch_or(bits, std::sync::atomic::Ordering::Release);
            unsafe {
                let _ = PostMessageW(Some(hwnd), WM_NULL, WPARAM(0), LPARAM(0));
            }
        }
    }
    if prev != 0 {
        let prev_fn: WNDPROC = unsafe { std::mem::transmute(prev) };
        unsafe { CallWindowProcW(prev_fn, hwnd, msg, wparam, lparam) }
    } else {
        unsafe { DefWindowProcW(hwnd, msg, wparam, lparam) }
    }
}
pub struct PointerCancelHook {
    hwnd: HWND,
    flags: std::sync::Arc<std::sync::atomic::AtomicU8>,
    touch_queue: NativeTouchQueue,
    generation: u64,
}
impl PointerCancelHook {
    pub fn install(
        hwnd: HWND,
        touch_queue: NativeTouchQueue,
        touch_wake: Option<NativeTouchWake>,
    ) -> Self {
        Self::install_inner(hwnd, touch_queue, touch_wake, false)
    }
    pub fn install_with_custom_frame(
        hwnd: HWND,
        touch_queue: NativeTouchQueue,
        touch_wake: Option<NativeTouchWake>,
    ) -> Self {
        Self::install_inner(hwnd, touch_queue, touch_wake, true)
    }
    fn install_inner(
        hwnd: HWND,
        touch_queue: NativeTouchQueue,
        touch_wake: Option<NativeTouchWake>,
        custom_frame: bool,
    ) -> Self {
        let flags = std::sync::Arc::new(std::sync::atomic::AtomicU8::new(0));
        let generation = NEXT_CANCEL_HOOK_GEN.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        let key = hwnd.0 as isize;
        let new_proc = pointer_cancel_wndproc as *const () as usize as isize;
        {
            let mut map = cancel_hooks().lock().expect("cancel hooks mutex");
            if let Some(existing) = map.get_mut(&key) {
                existing.cancel_flags = flags.clone();
                existing.touch_queue = touch_queue.clone();
                existing.touch_wake = touch_wake;
                existing.active_touch_ids.clear();
                existing.generation = generation;
                existing.detached = false;
                existing.custom_frame = custom_frame;
                return Self {
                    hwnd,
                    flags,
                    touch_queue,
                    generation,
                };
            }
        }
        let prev = unsafe { SetWindowLongPtrW(hwnd, GWLP_WNDPROC, new_proc) };
        if prev != 0 && prev != new_proc {
            let mut map = cancel_hooks().lock().expect("cancel hooks mutex");
            map.insert(
                key,
                CancelHookEntry {
                    prev_wndproc: prev,
                    cancel_flags: flags.clone(),
                    touch_queue: touch_queue.clone(),
                    touch_wake,
                    active_touch_ids: std::collections::HashSet::new(),
                    generation,
                    detached: false,
                    custom_frame,
                },
            );
        }
        Self {
            hwnd,
            flags,
            touch_queue,
            generation,
        }
    }
    pub fn flags(&self) -> std::sync::Arc<std::sync::atomic::AtomicU8> {
        self.flags.clone()
    }
    pub fn touch_queue(&self) -> NativeTouchQueue {
        self.touch_queue.clone()
    }
}
impl Drop for PointerCancelHook {
    fn drop(&mut self) {
        let key = self.hwnd.0 as isize;
        let new_proc = pointer_cancel_wndproc as *const () as usize as isize;
        let restore_prev = {
            let Ok(mut map) = cancel_hooks().lock() else {
                return;
            };
            let Some(entry) = map.get_mut(&key) else {
                return;
            };
            if entry.generation != self.generation {
                return;
            }
            entry.touch_wake = None;
            entry.active_touch_ids.clear();
            let current = unsafe { GetWindowLongPtrW(self.hwnd, GWLP_WNDPROC) };
            if current == new_proc && entry.prev_wndproc != 0 {
                map.remove(&key).map(|entry| entry.prev_wndproc)
            } else {
                entry.detached = true;
                None
            }
        };
        if let Some(prev) = restore_prev {
            let current = unsafe { GetWindowLongPtrW(self.hwnd, GWLP_WNDPROC) };
            if current == new_proc {
                unsafe {
                    let _ = SetWindowLongPtrW(self.hwnd, GWLP_WNDPROC, prev);
                }
            }
        }
    }
}
#[link(name = "bcrypt")]
unsafe extern "system" {
    fn BCryptOpenAlgorithmProvider(
        out: *mut *mut std::ffi::c_void,
        name: *const u16,
        implementation: *const u16,
        flags: u32,
    ) -> i32;
    fn BCryptHash(
        algorithm: *mut std::ffi::c_void,
        secret: *const u8,
        secret_len: u32,
        input: *const u8,
        input_len: u32,
        output: *mut u8,
        output_len: u32,
    ) -> i32;
    fn BCryptCloseAlgorithmProvider(algorithm: *mut std::ffi::c_void, flags: u32) -> i32;
}
pub fn instance_name(root: &Path, fixture: bool) -> Result<String, String> {
    let normalized = root
        .to_string_lossy()
        .trim_end_matches(['\\', '/'])
        .to_uppercase();
    let mut algorithm = std::ptr::null_mut();
    let mut digest = [0u8; 32];
    let name: Vec<u16> = "SHA256\0".encode_utf16().collect();
    unsafe {
        let opened =
            BCryptOpenAlgorithmProvider(&mut algorithm, name.as_ptr(), std::ptr::null(), 0);
        if opened != 0 {
            return Err(format!("SHA256 初始化失败：{opened}"));
        }
        let result = BCryptHash(
            algorithm,
            std::ptr::null(),
            0,
            normalized.as_ptr(),
            normalized.len() as u32,
            digest.as_mut_ptr(),
            32,
        );
        let closed = BCryptCloseAlgorithmProvider(algorithm, 0);
        if result != 0 || closed != 0 {
            return Err(format!("SHA256 失败：{result}/{closed}"));
        }
    }
    Ok(format!(
        "Local\\RDPPlus-{}-{}",
        if fixture { "Fixture27" } else { "Tray" },
        digest
            .iter()
            .map(|v| format!("{v:02X}"))
            .collect::<String>()
    ))
}
#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
pub struct Placement {
    pub width: f32,
    pub height: f32,
    pub x: i32,
    pub y: i32,
}
#[derive(Clone, Serialize, Deserialize)]
pub struct Preferences {
    pub placement: Option<Placement>,
    pub admin: bool,
}
impl Default for Preferences {
    fn default() -> Self {
        Self {
            placement: None,
            admin: true,
        }
    }
}
/// Loads window preferences. A damaged file (power loss, forced shutdown) must never stop the
/// app from opening: it is set aside as `*.bad` and defaults are used.
pub fn load(path: &Path) -> Preferences {
    match std::fs::read(path) {
        Ok(b) => serde_json::from_slice(&b).unwrap_or_else(|e| {
            let bad = path.with_extension("json.bad");
            let _ = std::fs::remove_file(&bad);
            let _ = std::fs::rename(path, &bad);
            eprintln!("窗口偏好文件无效，已改用默认设置：{e}");
            Preferences::default()
        }),
        Err(_) => Preferences::default(),
    }
}
/// Writes atomically (temp file + rename) so an interrupted save cannot corrupt the file.
pub fn save(path: &Path, p: &Preferences) -> Result<(), String> {
    let data = serde_json::to_vec_pretty(p).map_err(|e| e.to_string())?;
    let tmp = path.with_extension("json.tmp");
    std::fs::write(&tmp, data).map_err(|e| e.to_string())?;
    std::fs::rename(&tmp, path).map_err(|e| {
        let _ = std::fs::remove_file(&tmp);
        e.to_string()
    })
}
pub fn correct(saved: Option<&Placement>, area: [i32; 4], scale: f32) -> Placement {
    let aw = (area[2] - area[0]) as f32 / scale;
    let ah = (area[3] - area[1]) as f32 / scale;
    let (width, height) = match saved {
        Some(p) => (
            p.width.min(aw).max(760f32.min(aw)),
            p.height.min(ah).max(500f32.min(ah)),
        ),
        None => (
            (aw * 0.72).clamp(860., 1120.).min(aw),
            (ah * 0.74).clamp(560., 720.).min(ah),
        ),
    };
    let w = (width * scale).round() as i32;
    let h = (height * scale).round() as i32;
    let (x, y) = match saved {
        Some(p) => (
            p.x.clamp(area[0], area[2] - w),
            p.y.clamp(area[1], area[3] - h),
        ),
        None => (
            area[0] + (area[2] - area[0] - w) / 2,
            area[1] + (area[3] - area[1] - h) / 2,
        ),
    };
    Placement {
        width,
        height,
        x,
        y,
    }
}
pub fn hwnd<C: ComponentHandle>(ui: &C) -> HWND {
    let mut result = None;
    ui.window().with_winit_window(|w| {
        if let RawWindowHandle::Win32(h) = w.window_handle().expect("window handle").as_raw() {
            result = Some(HWND(h.hwnd.get() as *mut _));
        }
    });
    result.expect("Win32 window")
}
pub fn decorate<C: ComponentHandle>(ui: &C) -> Result<(), String> {
    unsafe {
        let handle = hwnd(ui);
        let background = 0x00e7f1f6u32;
        let ink = 0x0023261eu32;
        let border = 0x00c3d5dfu32;
        for (attribute, color) in [
            (DWMWA_CAPTION_COLOR, background),
            (DWMWA_TEXT_COLOR, ink),
            (DWMWA_BORDER_COLOR, border),
        ] {
            DwmSetWindowAttribute(handle, attribute, &color as *const u32 as *const _, 4)
                .map_err(|e| e.to_string())?;
        }
        let module = GetModuleHandleW(None).map_err(|e| e.to_string())?;
        for (kind, size) in [(ICON_SMALL, 16), (ICON_BIG, 48)] {
            let icon = LoadImageW(
                Some(module.into()),
                PCWSTR(1usize as *const u16),
                IMAGE_ICON,
                size,
                size,
                LR_SHARED,
            )
            .map_err(|e| e.to_string())?;
            SendMessageW(
                handle,
                WM_SETICON,
                Some(WPARAM(kind as usize)),
                Some(LPARAM(icon.0 as isize)),
            );
        }
        Ok(())
    }
}
pub fn decorate_session<C: ComponentHandle>(ui: &C) -> Result<(), String> {
    unsafe {
        let handle = hwnd(ui);
        let background = 0x001a1b13u32; // #131b1a (BGR)
        let ink = 0x00e4eff4u32;        // #f4efe4 (BGR)
        let border = 0x0035382au32;     // #2a3835 (BGR)
        for (attribute, color) in [
            (DWMWA_CAPTION_COLOR, background),
            (DWMWA_TEXT_COLOR, ink),
            (DWMWA_BORDER_COLOR, border),
        ] {
            let _ = DwmSetWindowAttribute(handle, attribute, &color as *const u32 as *const _, 4);
        }
        let module = GetModuleHandleW(None).map_err(|e| e.to_string())?;
        for (kind, size) in [(ICON_SMALL, 16), (ICON_BIG, 48)] {
            if let Ok(icon) = LoadImageW(
                Some(module.into()),
                PCWSTR(1usize as *const u16),
                IMAGE_ICON,
                size,
                size,
                LR_SHARED,
            ) {
                SendMessageW(
                    handle,
                    WM_SETICON,
                    Some(WPARAM(kind as usize)),
                    Some(LPARAM(icon.0 as isize)),
                );
            }
        }
        Ok(())
    }
}
pub fn sync_custom_frame(hwnd: HWND, is_fullscreen: bool) {
    unsafe {
        let margins = WinMargins {
            cx_left_width: 0,
            cx_right_width: 0,
            cy_top_height: if is_fullscreen { 0 } else { 1 },
            cy_bottom_height: 0,
        };
        let _ = DwmExtendFrameIntoClientArea(hwnd, &margins);
        let _ = SetWindowPos(
            hwnd,
            None,
            0,
            0,
            0,
            0,
            SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE,
        );
    }
}
pub fn start_window_drag<C: ComponentHandle>(ui: &C) {
    let mut started = false;
    ui.window().with_winit_window(|w| {
        if w.fullscreen().is_none() {
            started = w.drag_window().is_ok();
        }
    });
    if !started {
        let handle = hwnd(ui);
        unsafe {
            let style = GetWindowLongW(handle, GWL_STYLE) as u32;
            if (style & WS_CAPTION.0) != 0 {
                let _ = ReleaseCapture();
                let _ = PostMessageW(Some(handle), WM_SYSCOMMAND, WPARAM(0xF012), LPARAM(0));
            }
        }
    }
}
pub fn restore<C: ComponentHandle>(ui: &C, saved: Option<&Placement>) -> Result<Placement, String> {
    unsafe {
        let handle = hwnd(ui);
        let monitor = if let Some(p) = saved {
            let rect = RECT {
                left: p.x,
                top: p.y,
                right: p.x + 1,
                bottom: p.y + 1,
            };
            MonitorFromRect(&rect, MONITOR_DEFAULTTONEAREST)
        } else {
            MonitorFromWindow(handle, MONITOR_DEFAULTTONEAREST)
        };
        let mut info = MONITORINFO {
            cbSize: std::mem::size_of::<MONITORINFO>() as u32,
            ..Default::default()
        };
        GetMonitorInfoW(monitor, &mut info)
            .ok()
            .map_err(|e| e.to_string())?;
        let mut frame = (0i32, 0i32);
        ui.window().with_winit_window(|w| {
            let outer = w.outer_size();
            let inner = w.inner_size();
            frame = (
                (outer.width - inner.width) as i32,
                (outer.height - inner.height) as i32,
            );
        });
        let p = correct(
            saved,
            [
                info.rcWork.left,
                info.rcWork.top,
                info.rcWork.right - frame.0,
                info.rcWork.bottom - frame.1,
            ],
            ui.window().scale_factor(),
        );
        ui.window().with_winit_window(|w| {
            let _ = w.request_inner_size(slint::winit_030::winit::dpi::LogicalSize::new(
                p.width, p.height,
            ));
            w.set_outer_position(slint::winit_030::winit::dpi::PhysicalPosition::new(
                p.x, p.y,
            ));
        });
        Ok(p)
    }
}
pub fn placement<C: ComponentHandle>(ui: &C) -> Option<Placement> {
    let mut result = None;
    ui.window().with_winit_window(|w| {
        if !w.is_maximized() && w.is_minimized() != Some(true) {
            if let Ok(p) = w.outer_position() {
                let s = w.inner_size();
                let scale = w.scale_factor() as f32;
                result = Some(Placement {
                    width: s.width as f32 / scale,
                    height: s.height as f32 / scale,
                    x: p.x,
                    y: p.y,
                });
            }
        }
    });
    result
}
pub fn whole_window<C: ComponentHandle>(ui: &C, path: &Path) -> Result<(), String> {
    unsafe {
        let handle = hwnd(ui);
        let mut rect = RECT::default();
        GetWindowRect(handle, &mut rect).map_err(|e| e.to_string())?;
        let w = rect.right - rect.left;
        let h = rect.bottom - rect.top;
        let dc = GetWindowDC(Some(handle));
        let memory = CreateCompatibleDC(Some(dc));
        let bitmap = CreateCompatibleBitmap(dc, w, h);
        if bitmap.is_invalid() {
            return Err("整窗截图位图创建失败".into());
        }
        let old = SelectObject(memory, bitmap.into());
        // Capture only this application's HWND, including DWM's native frame.
        let captured = PrintWindow(handle, memory, 2);
        let mut pixels = vec![0u8; (w * h * 4) as usize];
        let mut info = BITMAPINFO::default();
        info.bmiHeader = BITMAPINFOHEADER {
            biSize: std::mem::size_of::<BITMAPINFOHEADER>() as u32,
            biWidth: w,
            biHeight: -h,
            biPlanes: 1,
            biBitCount: 32,
            biCompression: BI_RGB.0,
            ..Default::default()
        };
        SelectObject(memory, old);
        let lines = GetDIBits(
            memory,
            bitmap,
            0,
            h as u32,
            Some(pixels.as_mut_ptr().cast()),
            &mut info,
            DIB_RGB_COLORS,
        );
        DeleteObject(bitmap.into())
            .ok()
            .map_err(|e| e.to_string())?;
        DeleteDC(memory).ok().map_err(|e| e.to_string())?;
        ReleaseDC(Some(handle), dc);
        if captured == 0 || lines != h {
            return Err("整窗截图失败".into());
        }
        for p in pixels.chunks_exact_mut(4) {
            p.swap(0, 2);
            p[3] = 255;
        }
        let mut encoder = png::Encoder::new(
            std::fs::File::create(path).map_err(|e| e.to_string())?,
            w as u32,
            h as u32,
        );
        encoder.set_color(png::ColorType::Rgba);
        encoder.set_depth(png::BitDepth::Eight);
        encoder
            .write_header()
            .and_then(|mut w| w.write_image_data(&pixels))
            .map_err(|e| e.to_string())
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn default_and_restored_bounds() {
        let p = correct(None, [0, 0, 2560, 1560], 1.5);
        assert_eq!(p.width, 1120.);
        assert_eq!(p.height, 720.);
        let old = Placement {
            width: 1050.,
            height: 680.,
            x: 9900,
            y: -9000,
        };
        let p = correct(Some(&old), [0, 0, 1920, 1040], 1.5);
        assert_eq!(p.width, 1050.);
        assert!(p.x >= 0 && p.y >= 0 && p.x + (p.width * 1.5) as i32 <= 1920);
        let small = correct(None, [0, 0, 1280, 720], 2.);
        assert_eq!((small.width, small.height), (640., 360.));
    }
    #[test]
    fn damaged_preferences_fall_back_to_defaults() {
        let dir = std::env::temp_dir().join(format!("rdpplus-prefs-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let path = dir.join("native-window.json");
        std::fs::write(&path, b"{\"placement\":{\"width\":9\0\0\0").unwrap();
        let p = load(&path);
        assert!(p.placement.is_none() && p.admin);
        assert!(!path.exists() && dir.join("native-window.json.bad").exists());
        let saved = Preferences { admin: false, ..Preferences::default() };
        save(&path, &saved).unwrap();
        save(&path, &saved).unwrap();
        assert!(!load(&path).admin && !dir.join("native-window.json.tmp").exists());
        let _ = std::fs::remove_dir_all(&dir);
    }
    #[test]
    fn preferences_round_trip() {
        let p = Preferences {
            placement: Some(Placement {
                width: 950.,
                height: 620.,
                x: 12,
                y: 34,
            }),
            admin: false,
        };
        let q: Preferences = serde_json::from_slice(&serde_json::to_vec(&p).unwrap()).unwrap();
        assert_eq!(p.placement, q.placement);
        assert!(!q.admin);
    }
}

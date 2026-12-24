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
#[link(name = "user32")]
unsafe extern "system" {
    fn PrintWindow(hwnd: HWND, hdc: HDC, flags: u32) -> i32;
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
    let interop = windows::core::factory::<InputPane, IInputPaneInterop>()?;
    unsafe { interop.GetForWindow(hwnd) }
}
pub const FLAG_POINTER_CANCEL: u8 = 1 << 0;
pub const FLAG_APP_DEACTIVATE: u8 = 1 << 1;
static NEXT_CANCEL_HOOK_GEN: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(1);
struct CancelHookEntry {
    prev_wndproc: isize,
    cancel_flags: std::sync::Arc<std::sync::atomic::AtomicU8>,
    generation: u64,
    detached: bool,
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
    const WM_POINTERCAPTURECHANGED_MSG: u32 = 0x024C;
    const WM_CANCELMODE_MSG: u32 = 0x001F;
    const WM_ACTIVATEAPP_MSG: u32 = 0x001C;
    const WM_NCDESTROY_MSG: u32 = 0x0082;
    let key = hwnd.0 as isize;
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
            WM_POINTERCAPTURECHANGED_MSG | WM_CANCELMODE_MSG => FLAG_POINTER_CANCEL,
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
    generation: u64,
}
impl PointerCancelHook {
    pub fn install(hwnd: HWND) -> Self {
        let flags = std::sync::Arc::new(std::sync::atomic::AtomicU8::new(0));
        let generation = NEXT_CANCEL_HOOK_GEN.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        let key = hwnd.0 as isize;
        let new_proc = pointer_cancel_wndproc as *const () as usize as isize;
        {
            let mut map = cancel_hooks().lock().expect("cancel hooks mutex");
            if let Some(existing) = map.get_mut(&key) {
                existing.cancel_flags = flags.clone();
                existing.generation = generation;
                existing.detached = false;
                return Self { hwnd, flags, generation };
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
                    generation,
                    detached: false,
                },
            );
        }
        Self { hwnd, flags, generation }
    }
    pub fn flags(&self) -> std::sync::Arc<std::sync::atomic::AtomicU8> {
        self.flags.clone()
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
            (aw * 0.76).clamp(1040., 1180.).min(aw),
            (ah * 0.76).clamp(660., 760.).min(ah),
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
        assert_eq!(p.width, 1180.);
        assert_eq!(p.height, 760.);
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
        std::fs::write(&path, b"{\"placement\":{\"width\":9   ").unwrap();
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

use crate::viewer::{Command, wire};
use std::sync::Mutex;
use windows::Win32::{
    Foundation::{HWND, LPARAM, LRESULT, WPARAM},
    UI::{
        Input::KeyboardAndMouse::{GetAsyncKeyState, VK_CONTROL, VK_MENU},
        WindowsAndMessaging::*,
    },
};
struct Capture {
    window: usize,
    tx: std::sync::mpsc::Sender<Command>,
    hook: usize,
}
static CAPTURE: Mutex<Option<Capture>> = Mutex::new(None);
pub fn active() -> bool {
    CAPTURE.lock().expect("keyboard mutex").is_some()
}
pub fn set(window: Option<(HWND, std::sync::mpsc::Sender<Command>)>) -> Result<(), String> {
    let mut capture = CAPTURE.lock().expect("keyboard mutex");
    if let Some(old) = capture.take() {
        unsafe {
            UnhookWindowsHookEx(HHOOK(old.hook as *mut _)).map_err(|e| e.to_string())?;
        }
    }
    if let Some((window, tx)) = window {
        let hook = unsafe {
            SetWindowsHookExW(
                WH_KEYBOARD_LL,
                Some(keyboard),
                Some(
                    windows::Win32::System::LibraryLoader::GetModuleHandleW(None)
                        .map_err(|e| e.to_string())?
                        .into(),
                ),
                0,
            )
        }
        .map_err(|e| e.to_string())?;
        *capture = Some(Capture {
            window: window.0 as usize,
            tx,
            hook: hook.0 as usize,
        });
    }
    Ok(())
}
pub fn scancode_from_winit(sc: u32) -> Option<u16> {
    if (0x0001..=0x007f).contains(&sc) {
        Some(sc as u16)
    } else if (0xE001..=0xE07f).contains(&sc) {
        Some(0x100 | (sc & 0xff) as u16)
    } else {
        None
    }
}
pub fn scancode_from_hook(scan_code: u32, flags: u32) -> Option<u16> {
    let base = (scan_code & 0xff) as u16;
    if base == 0 || base > 0x7f {
        return None;
    }
    Some(base | if flags & 1 != 0 { 0x100 } else { 0 })
}
pub fn key_payload(scan: u16, down: bool, repeat: bool) -> [u8; 4] {
    [scan as u8, (scan >> 8) as u8, down as u8, (down && repeat) as u8]
}
unsafe extern "system" fn keyboard(code: i32, w: WPARAM, l: LPARAM) -> LRESULT {
    if code < 0 {
        return unsafe { CallNextHookEx(None, code, w, l) };
    }
    let capture = CAPTURE.lock().expect("keyboard mutex");
    if let Some(c) = capture.as_ref() {
        if unsafe { GetForegroundWindow() }.0 as usize == c.window {
            let k = unsafe { &*(l.0 as *const KBDLLHOOKSTRUCT) };
            let down = k.flags.0 & 0x80 == 0;
            if k.vkCode == 8
                && down
                && unsafe { GetAsyncKeyState(VK_CONTROL.0 as i32) } < 0
                && unsafe { GetAsyncKeyState(VK_MENU.0 as i32) } < 0
            {
                if c.tx.send(Command::Release).is_err() {
                    eprintln!("keyboard release failed: session ended");
                }
                drop(capture);
                if let Err(e) = set(None) {
                    eprintln!("keyboard hook release failed: {e}");
                }
                return LRESULT(1);
            }
            if let Some(scan) = scancode_from_hook(k.scanCode, k.flags.0) {
                let payload = key_payload(scan, down, down);
                if c.tx.send(Command::Wire(wire(5, &payload))).is_err() {
                    eprintln!("captured keyboard: session ended");
                }
                return LRESULT(1);
            }
        }
    }
    unsafe { CallNextHookEx(None, code, w, l) }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn scancode_conversion_and_key_payload() {
        assert_eq!(scancode_from_winit(0x1e), Some(0x1e));
        assert_eq!(scancode_from_winit(0xE048), Some(0x148));
        assert_eq!(scancode_from_winit(0), None);
        assert_eq!(scancode_from_winit(0x80), None);
        assert_eq!(scancode_from_winit(0xE11d), None);
        assert_eq!(scancode_from_hook(0x1e, 0), Some(0x1e));
        assert_eq!(scancode_from_hook(0x48, 1), Some(0x148));
        assert_eq!(scancode_from_hook(0, 0), None);
        assert_eq!(scancode_from_hook(0x80, 0), None);
        assert_eq!(key_payload(0x1e, true, true), [0x1e, 0x00, 1, 1]);
        assert_eq!(key_payload(0x1e, true, false), [0x1e, 0x00, 1, 0]);
        assert_eq!(key_payload(0x1e, false, true), [0x1e, 0x00, 0, 0]);
        assert_eq!(key_payload(0x148, false, false), [0x48, 0x01, 0, 0]);
    }
}

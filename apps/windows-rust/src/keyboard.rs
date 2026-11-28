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
            let scan = (k.scanCode as u16 & 0xff) | if k.flags.0 & 1 != 0 { 0x100 } else { 0 };
            if scan != 0 {
                let mut payload = scan.to_le_bytes().to_vec();
                payload.push(down as u8);
                payload.push(1);
                if c.tx.send(Command::Wire(wire(5, &payload))).is_err() {
                    eprintln!("captured keyboard: session ended");
                }
                return LRESULT(1);
            }
        }
    }
    unsafe { CallNextHookEx(None, code, w, l) }
}

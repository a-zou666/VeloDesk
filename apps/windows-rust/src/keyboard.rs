use crate::viewer::{Command, wire};
use std::sync::{Mutex, mpsc::Sender};
use windows::Win32::{
    Foundation::{HWND, LPARAM, LRESULT, WPARAM},
    UI::{
        Input::KeyboardAndMouse::{MAPVK_VK_TO_VSC_EX, MapVirtualKeyW, VK_LWIN, VK_RWIN},
        WindowsAndMessaging::*,
    },
};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Mode {
    Off,
    WinOnly,
    Full,
}

#[derive(Debug, PartialEq, Eq)]
enum Route {
    Local,
    Suppress,
    Forward([u8; 4]),
    Escape,
}

pub fn is_win(scan: u16) -> bool {
    matches!(scan, 0x15b | 0x15c)
}

#[derive(Default)]
struct Keys {
    held: Vec<u16>,
    // A reset can release remote keys before the physical chord ends.
    pending_ups: Vec<u16>,
}

impl Keys {
    fn route(&mut self, mode: Mode, scan: u16, down: bool) -> Route {
        if mode == Mode::Off {
            return Route::Local;
        }
        if let Some(index) = self.pending_ups.iter().position(|&key| key == scan) {
            if !down {
                self.pending_ups.swap_remove(index);
            }
            return Route::Suppress;
        }
        let held = self.held.iter().position(|&key| key == scan);
        if !down {
            // Pair each release with its original route, even if Win went up first.
            if let Some(index) = held {
                self.held.remove(index);
                return Route::Forward(key_payload(scan, false, false));
            }
            return if mode == Mode::Full || is_win(scan) {
                Route::Suppress
            } else {
                Route::Local
            };
        }
        if mode == Mode::WinOnly
            && !is_win(scan)
            && held.is_none()
            && !self.held.iter().copied().any(is_win)
        {
            return Route::Local;
        }
        if mode == Mode::Full
            && scan == 0x0e
            && held.is_none()
            && self.held.iter().any(|&key| matches!(key, 0x1d | 0x11d))
            && self.held.iter().any(|&key| matches!(key, 0x38 | 0x138))
        {
            self.pending_ups.push(scan);
            return Route::Escape;
        }
        if held.is_none() {
            self.held.push(scan);
        }
        Route::Forward(key_payload(scan, true, held.is_some()))
    }

    fn drain(&mut self) -> impl Iterator<Item = [u8; 4]> + '_ {
        self.pending_ups.extend_from_slice(&self.held);
        self.held
            .drain(..)
            .rev()
            .map(|scan| key_payload(scan, false, false))
    }
}

struct Capture {
    owner: usize,
    mode: Mode,
    tx: Sender<Command>,
    keys: Keys,
}

fn send(tx: &Sender<Command>, command: Command) {
    if tx.send(command).is_err() {
        eprintln!("captured keyboard: session ended");
    }
}

impl Capture {
    fn drain(&mut self) {
        for payload in self.keys.drain() {
            send(&self.tx, Command::Wire(wire(5, &payload)));
        }
    }

    fn handle(&mut self, scan: u16, down: bool) -> bool {
        match self.keys.route(self.mode, scan, down) {
            Route::Local => return false,
            Route::Suppress => {}
            Route::Forward(payload) => send(&self.tx, Command::Wire(wire(5, &payload))),
            Route::Escape => {
                self.drain();
                send(&self.tx, Command::Release);
                self.mode = Mode::WinOnly;
            }
        }
        true
    }
}

struct Hook {
    handle: Option<usize>,
    capture: Option<Capture>,
}

impl Hook {
    fn owned(&mut self, owner: usize) -> Option<&mut Capture> {
        self.capture.as_mut().filter(|c| c.owner == owner)
    }

    fn bind(&mut self, owner: usize, mode: Mode, tx: &Sender<Command>) {
        if let Some(c) = self.owned(owner) {
            if c.mode != mode {
                c.drain();
                c.mode = mode;
            }
            return;
        }
        // Focus gain can arrive before the previous window's focus loss.
        if let Some(mut old) = self.capture.take() {
            old.drain();
            send(&old.tx, Command::Release);
        }
        self.capture = Some(Capture {
            owner,
            mode,
            tx: tx.clone(),
            keys: Keys::default(),
        });
    }

    fn release_owner(&mut self, owner: usize) {
        if let Some(c) = self.owned(owner) {
            c.drain();
            self.capture = None;
        }
    }
}

static HOOK: Mutex<Hook> = Mutex::new(Hook {
    handle: None,
    capture: None,
});

pub fn is_full_active(owner: HWND) -> bool {
    HOOK.lock()
        .expect("keyboard mutex")
        .owned(owner.0 as usize)
        .is_some_and(|c| c.mode == Mode::Full)
}

pub fn drain(owner: HWND) {
    if let Some(c) = HOOK.lock().expect("keyboard mutex").owned(owner.0 as usize) {
        c.drain();
    }
}

pub fn release_owner(owner: HWND) -> Result<(), String> {
    let mut hook = HOOK.lock().expect("keyboard mutex");
    hook.release_owner(owner.0 as usize);
    if hook.capture.is_none()
        && let Some(handle) = hook.handle
    {
        unsafe { UnhookWindowsHookEx(HHOOK(handle as *mut _)) }.map_err(|e| e.to_string())?;
        hook.handle = None;
    }
    Ok(())
}

pub fn set(owner: HWND, mode: Mode, tx: &Sender<Command>) -> Result<(), String> {
    // Focus is an explicit session state supplied by the UI event loop.  The
    // low-level hook must not consult the foreground window again because a
    // transient app transition can otherwise leak a Win key-up locally.
    if mode == Mode::Off {
        return release_owner(owner);
    }
    let mut state = HOOK.lock().expect("keyboard mutex");
    if state.handle.is_none() {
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
        state.handle = Some(hook.0 as usize);
    }
    state.bind(owner.0 as usize, mode, tx);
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
    [
        scan as u8,
        (scan >> 8) as u8,
        down as u8,
        (down && repeat) as u8,
    ]
}

fn hook_scan(vk: u32, scan: u32, flags: u32) -> Option<u16> {
    if vk == u32::from(VK_LWIN.0) {
        Some(0x15b)
    } else if vk == u32::from(VK_RWIN.0) {
        Some(0x15c)
    } else if scan == 0 {
        // Virtual-key input may omit the hardware scan for a companion key.
        scancode_from_winit(unsafe { MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX) })
    } else {
        scancode_from_hook(scan, flags)
    }
}

unsafe extern "system" fn keyboard(code: i32, w: WPARAM, l: LPARAM) -> LRESULT {
    if code == HC_ACTION as i32 {
        let mut hook = HOOK.lock().expect("keyboard mutex");
        if let Some(c) = hook.capture.as_mut() {
            let k = unsafe { &*(l.0 as *const KBDLLHOOKSTRUCT) };
            if let Some(scan) = hook_scan(k.vkCode, k.scanCode, k.flags.0)
                && c.handle(scan, k.flags.0 & LLKHF_UP.0 == 0)
            {
                return LRESULT(1);
            }
        }
    }
    unsafe { CallNextHookEx(None, code, w, l) }
}
#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::mpsc::{self, Receiver};

    fn test_hook(owner: usize, mode: Mode) -> (Hook, Sender<Command>, Receiver<Command>) {
        let (tx, rx) = mpsc::channel();
        let mut hook = Hook {
            handle: None,
            capture: None,
        };
        hook.bind(owner, mode, &tx);
        (hook, tx, rx)
    }

    fn expect_key(rx: &Receiver<Command>, payload: [u8; 4]) {
        let Command::Wire(bytes) = rx.try_recv().unwrap() else {
            panic!("expected key")
        };
        assert_eq!(bytes, wire(5, &payload));
    }

    #[test]
    fn both_windows_keys_are_suppressed_and_always_extended() {
        for (vk, scan) in [(0x5b, 0x15b), (0x5c, 0x15c)] {
            assert_eq!(hook_scan(vk, vk, 1), Some(scan));
            assert_eq!(hook_scan(vk, 0, 0x80), Some(scan));
            let (mut hook, _, rx) = test_hook(1, Mode::WinOnly);
            let c = hook.owned(1).unwrap();
            assert!(c.handle(scan, true));
            assert!(c.handle(scan, false));
            expect_key(&rx, [vk as u8, 1, 1, 0]);
            expect_key(&rx, [vk as u8, 1, 0, 0]);
            assert!(rx.try_recv().is_err());
        }
    }

    #[test]
    fn win_shortcuts_keep_the_original_release_order() {
        for companion in [0x13, 0x12, 0x20] {
            // R, E, D
            for win_first in [true, false] {
                let (mut hook, _, rx) = test_hook(1, Mode::WinOnly);
                let c = hook.owned(1).unwrap();
                assert!(!c.handle(companion, true));
                assert!(!c.handle(companion, false));
                assert!(c.handle(0x15b, true));
                assert!(c.handle(companion, true));
                expect_key(&rx, [0x5b, 1, 1, 0]);
                expect_key(&rx, [companion as u8, 0, 1, 0]);
                let releases = if win_first {
                    [0x15b, companion]
                } else {
                    [companion, 0x15b]
                };
                for key in releases {
                    assert!(c.handle(key, false));
                    expect_key(&rx, [key as u8, (key >> 8) as u8, 0, 0]);
                }
                assert!(!c.handle(companion, true));
                assert!(rx.try_recv().is_err());
            }
        }
    }

    #[test]
    fn repeats_require_an_outstanding_down_for_that_scan() {
        let mut keys = Keys::default();
        let mode = Mode::WinOnly;
        assert_eq!(
            keys.route(mode, 0x15c, true),
            Route::Forward([0x5c, 1, 1, 0])
        );
        assert_eq!(
            keys.route(mode, 0x15c, true),
            Route::Forward([0x5c, 1, 1, 1])
        );
        assert_eq!(
            keys.route(mode, 0x13, true),
            Route::Forward([0x13, 0, 1, 0])
        );
        assert_eq!(
            keys.route(mode, 0x15c, false),
            Route::Forward([0x5c, 1, 0, 0])
        );
        assert_eq!(
            keys.route(mode, 0x13, true),
            Route::Forward([0x13, 0, 1, 1])
        );
        assert_eq!(
            keys.route(mode, 0x13, false),
            Route::Forward([0x13, 0, 0, 0])
        );
        assert_eq!(
            keys.route(mode, 0x15c, true),
            Route::Forward([0x5c, 1, 1, 0])
        );
    }

    #[test]
    fn either_win_key_keeps_the_chord_active() {
        let mut keys = Keys::default();
        let mode = Mode::WinOnly;
        keys.route(mode, 0x15b, true);
        keys.route(mode, 0x15c, true);
        keys.route(mode, 0x15b, false);
        assert_eq!(
            keys.route(mode, 0x20, true),
            Route::Forward([0x20, 0, 1, 0])
        );
        keys.route(mode, 0x15c, false);
        assert_eq!(keys.route(mode, 0x12, true), Route::Local);
        assert_eq!(
            keys.route(mode, 0x20, false),
            Route::Forward([0x20, 0, 0, 0])
        );
    }

    #[test]
    fn focus_loss_drains_once_and_refocus_starts_clean() {
        let (mut hook, tx, rx) = test_hook(1, Mode::WinOnly);
        let c = hook.owned(1).unwrap();
        c.handle(0x15b, true);
        c.handle(0x13, true);
        hook.release_owner(1);
        hook.release_owner(1);
        assert!(hook.owned(1).is_none());
        expect_key(&rx, [0x5b, 1, 1, 0]);
        expect_key(&rx, [0x13, 0, 1, 0]);
        expect_key(&rx, [0x13, 0, 0, 0]);
        expect_key(&rx, [0x5b, 1, 0, 0]);
        hook.bind(1, Mode::WinOnly, &tx);
        let c = hook.owned(1).unwrap();
        assert!(!c.handle(0x13, true));
        assert!(c.handle(0x15b, true));
        expect_key(&rx, [0x5b, 1, 1, 0]);
        assert!(rx.try_recv().is_err());
    }

    #[test]
    fn mode_switch_releases_alt_tab_and_absorbs_late_ups() {
        let mut keys = Keys::default();
        assert_eq!(keys.route(Mode::Off, 0x15b, true), Route::Local);
        assert_eq!(keys.route(Mode::Off, 0x15b, false), Route::Local);
        let (mut hook, tx, rx) = test_hook(1, Mode::WinOnly);
        assert!(!hook.owned(1).unwrap().handle(0x38, true));
        hook.bind(1, Mode::Full, &tx);
        let c = hook.owned(1).unwrap();
        assert!(c.handle(0x38, true));
        assert!(c.handle(0x0f, true));
        hook.bind(1, Mode::Full, &tx);
        hook.bind(1, Mode::WinOnly, &tx);
        expect_key(&rx, [0x38, 0, 1, 0]);
        expect_key(&rx, [0x0f, 0, 1, 0]);
        expect_key(&rx, [0x0f, 0, 0, 0]);
        expect_key(&rx, [0x38, 0, 0, 0]);
        let c = hook.owned(1).unwrap();
        assert!(c.handle(0x0f, true));
        assert!(c.handle(0x0f, false));
        assert!(c.handle(0x38, false));
        assert!(!c.handle(0x0f, true));
        assert!(rx.try_recv().is_err());
    }

    #[test]
    fn escape_uses_held_modifiers_and_resumes_win_only() {
        for extended in [0, 0x100] {
            let (mut hook, _, rx) = test_hook(1, Mode::Full);
            let c = hook.owned(1).unwrap();
            let ctrl = extended | 0x1d;
            let alt = extended | 0x38;
            for scan in [ctrl, alt] {
                assert!(c.handle(scan, true));
                expect_key(&rx, key_payload(scan, true, false));
            }
            assert!(c.handle(0x0e, true));
            assert_eq!(c.mode, Mode::WinOnly);
            for scan in [alt, ctrl] {
                expect_key(&rx, key_payload(scan, false, false));
            }
            assert!(matches!(rx.try_recv(), Ok(Command::Release)));
            assert!(c.handle(0x0e, true));
            for scan in [ctrl, alt, 0x0e] {
                assert!(c.handle(scan, false));
            }
            assert!(!c.handle(0x0e, true));
            assert!(c.handle(0x15c, true));
            expect_key(&rx, [0x5c, 1, 1, 0]);
            assert!(rx.try_recv().is_err());
        }
    }

    #[test]
    fn releasing_either_modifier_before_backspace_cancels_escape() {
        for released in [0x1d, 0x38] {
            let mut keys = Keys::default();
            keys.route(Mode::Full, 0x1d, true);
            keys.route(Mode::Full, 0x38, true);
            keys.route(Mode::Full, released, false);
            assert_eq!(
                keys.route(Mode::Full, 0x0e, true),
                Route::Forward([0x0e, 0, 1, 0])
            );
        }
    }

    #[test]
    fn late_focus_loss_cannot_release_another_window() {
        let (mut hook, _, first) = test_hook(1, Mode::WinOnly);
        hook.owned(1).unwrap().handle(0x15b, true);
        let (tx, second) = mpsc::channel();
        hook.bind(2, Mode::Full, &tx);
        expect_key(&first, [0x5b, 1, 1, 0]);
        expect_key(&first, [0x5b, 1, 0, 0]);
        assert!(matches!(first.try_recv(), Ok(Command::Release)));
        assert!(hook.owned(2).unwrap().handle(0x1e, true));
        hook.release_owner(1);
        assert!(hook.owned(1).is_none());
        let c = hook.owned(2).unwrap();
        assert_eq!(c.mode, Mode::Full);
        assert!(c.handle(0x1e, false));
        expect_key(&second, [0x1e, 0, 1, 0]);
        expect_key(&second, [0x1e, 0, 0, 0]);
        assert!(second.try_recv().is_err());
    }

    #[test]
    fn scancode_conversion_and_key_payload() {
        assert_eq!(scancode_from_winit(0x1e), Some(0x1e));
        assert_eq!(scancode_from_winit(0xE048), Some(0x148));
        assert!(scancode_from_winit(0xe05b).is_some_and(is_win));
        assert!(scancode_from_winit(0xe05c).is_some_and(is_win));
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

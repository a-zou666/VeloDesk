//go:build windows

package main

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"golang.org/x/sys/windows"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"unsafe"
)

func hideChild(cmd *exec.Cmd) { cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true} }
func lockDesktop(directory string) (func(), error) {
	name, _ := windows.UTF16PtrFromString("Local\\RDPPlus-Desktop-" + tokenHash(directory))
	handle, e := windows.CreateMutex(nil, false, name)
	if e != nil {
		if handle != 0 {
			windows.CloseHandle(handle)
		}
		return nil, errors.New("RDPPlus 已在运行，请使用已打开的窗口")
	}
	return func() { windows.CloseHandle(handle) }, nil
}
func watchSignalParent() {
	id, e := strconv.Atoi(os.Getenv("RDPPLUS_SIGNAL_PARENT"))
	if e != nil || id <= 0 {
		return
	}
	handle, e := windows.OpenProcess(windows.SYNCHRONIZE, false, uint32(id))
	if e != nil {
		os.Exit(0)
	}
	go func() { windows.WaitForSingleObject(handle, windows.INFINITE); windows.CloseHandle(handle); os.Exit(0) }()
}
func desktopParent() (func() bool, func()) {
	id, e := strconv.Atoi(os.Getenv("RDPPLUS_DESKTOP_PARENT"))
	if e != nil || id <= 0 {
		return func() bool { return false }, func() {}
	}
	handle, e := windows.OpenProcess(windows.SYNCHRONIZE, false, uint32(id))
	if e != nil {
		return func() bool { return false }, func() {}
	}
	return func() bool {
		state, err := windows.WaitForSingleObject(handle, 0)
		return err == nil && state == uint32(windows.WAIT_TIMEOUT)
	}, func() { windows.CloseHandle(handle) }
}

// The existing open-window action now wakes the native application's event.
// The bridge's authentication, viewer handles and SdpAuth remain unchanged.
func nativeWindowEvent(root string) string {
	absolute, e := filepath.Abs(root)
	if e != nil {
		panic(e)
	}
	digest := sha256.Sum256([]byte(strings.ToUpper(strings.TrimRight(absolute, `\/`))))
	return `Local\RDPPlus-Tray-` + strings.ToUpper(hex.EncodeToString(digest[:])) + "-Open"
}
func openDesktopWindow(address, profile string) error {
	executable, e := os.Executable()
	if e != nil {
		return e
	}
	root := filepath.Dir(executable)
	name, e := windows.UTF16PtrFromString(nativeWindowEvent(root))
	if e != nil {
		return e
	}
	event, e := windows.OpenEvent(windows.EVENT_MODIFY_STATE, false, name)
	if e == nil {
		defer windows.CloseHandle(event)
		return windows.SetEvent(event)
	}
	if e != windows.ERROR_FILE_NOT_FOUND {
		return e
	}
	if os.Getenv("RDPPLUS_DESKTOP_PARENT") != "" {
		return errors.New("原生主窗口未运行，请从 RDPPlus 快捷方式启动")
	}
	cmd := exec.Command(filepath.Join(root, "RDPPlus.exe"), "--window-state", filepath.Join(filepath.Dir(profile), "window.json"))
	cmd.SysProcAttr = &syscall.SysProcAttr{CreationFlags: windows.CREATE_NO_WINDOW}
	if e := cmd.Start(); e != nil {
		return e
	}
	go cmd.Wait()
	return nil
}

func desktopWindowCommand(path, address, profile string) *exec.Cmd {
	args := []string{"--app=" + address, "--user-data-dir=" + profile, "--no-first-run", "--disable-background-mode", "--disable-extensions"}
	// Chromium can reject resizeTo in an app window. Supply native bounds for a
	// new profile or an oversized saved placement; leave fitting user sizes alone.
	{
		user32 := windows.NewLazySystemDLL("user32.dll")
		var area struct{ Left, Top, Right, Bottom int32 }
		ok, _, _ := user32.NewProc("SystemParametersInfoW").Call(0x0030, 0, uintptr(unsafe.Pointer(&area)), 0)
		dpi, _, _ := user32.NewProc("GetDpiForSystem").Call()
		if ok != 0 && dpi != 0 {
			aw, ah := int(area.Right-area.Left)*96/int(dpi), int(area.Bottom-area.Top)*96/int(dpi)
			preferences, err := os.ReadFile(filepath.Join(profile, "Default", "Preferences"))
			if os.IsNotExist(err) || err == nil && savedDesktopOversized(preferences, aw, ah) {
				w, h, x, y := desktopBounds(aw, ah)
				args = append(args, fmt.Sprintf("--window-size=%d,%d", w, h), fmt.Sprintf("--window-position=%d,%d", int(area.Left)*96/int(dpi)+x, int(area.Top)*96/int(dpi)+y))
			}
		}
	}
	cmd := exec.Command(path, args...)
	// This is the visible application, not a background helper. SW_HIDE hides
	// Chromium's first window and makes a subsequent launch appear necessary.
	cmd.SysProcAttr = &syscall.SysProcAttr{CreationFlags: windows.CREATE_NO_WINDOW}
	return cmd
}

func savedDesktopOversized(preferences []byte, width, height int) bool {
	var root map[string]any
	if json.Unmarshal(preferences, &root) != nil {
		return false
	}
	var oversized func(map[string]any, bool) bool
	oversized = func(object map[string]any, placement bool) bool {
		if placement {
			left, l := object["left"].(float64)
			right, r := object["right"].(float64)
			top, t := object["top"].(float64)
			bottom, b := object["bottom"].(float64)
			if l && r && t && b && (right-left > float64(width) || bottom-top > float64(height)) {
				return true
			}
		}
		for key, value := range object {
			if child, ok := value.(map[string]any); ok && oversized(child, placement || key == "window_placement" || key == "app_window_placement") {
				return true
			}
		}
		return false
	}
	return oversized(root, false)
}

func desktopBounds(aw, ah int) (w, h, x, y int) {
	w = min(1180, aw*90/100)
	h = min(860, ah*92/100)
	return w, h, (aw - w) / 2, (ah - h) / 2
}

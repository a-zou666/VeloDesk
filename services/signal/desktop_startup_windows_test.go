//go:build windows

package main

import (
	"path/filepath"
	"strings"
	"testing"
	"unsafe"

	"golang.org/x/sys/windows"
)

func TestDesktopWindowIsNotStartedHidden(t *testing.T) {
	profile := filepath.Join(t.TempDir(), "browser")
	cmd := desktopWindowCommand("chrome.exe", "http://127.0.0.1:8080/#test", profile)
	if cmd.SysProcAttr == nil || cmd.SysProcAttr.HideWindow {
		t.Fatal("first GUI window inherits SW_HIDE")
	}
	if cmd.SysProcAttr.CreationFlags&windows.CREATE_NO_WINDOW == 0 {
		t.Fatal("unexpected console window")
	}
	if !strings.Contains(strings.Join(cmd.Args, "\n"), "--user-data-dir="+profile) {
		t.Fatal("private browser profile missing")
	}
}

func TestDesktopBoundsFitWorkingAreaAtEveryScale(t *testing.T) {
	for _, area := range [][2]int{{1280, 720}, {1366, 768}, {2560, 1600}} {
		for _, scale := range []float64{1, 1.5, 2} {
			aw, ah := int(float64(area[0])/scale), int(float64(area[1])/scale)
			w, h, x, y := desktopBounds(aw, ah)
			if w > 1180 || h > 860 || w > aw || h > ah || x < 0 || y < 0 || x+w > aw || y+h > ah {
				t.Fatal(area, scale, w, h, x, y)
			}
		}
	}
}

func TestSavedAppWindowOnlyCorrectsOversizedPlacement(t *testing.T) {
	prefs := []byte(`{"browser":{"app_window_placement":{"app":{"left":100,"top":20,"right":1280,"bottom":880}}}}`)
	if !savedDesktopOversized(prefs, 1280, 720) {
		t.Fatal("oversized saved app was not corrected")
	}
	if savedDesktopOversized(prefs, 1366, 900) {
		t.Fatal("fitting user placement would be reset")
	}
	if savedDesktopOversized([]byte(`{"unrelated":{"left":0,"top":0,"right":99999,"bottom":99999}}`), 1280, 720) {
		t.Fatal("unrelated preference treated as a window")
	}
}

func TestAdminHostLaunchContract(t *testing.T) {
	if unsafe.Sizeof(uintptr(0)) == 8 && unsafe.Sizeof(shellExecuteInfo{}) != 112 {
		t.Fatal("SHELLEXECUTEINFO layout is invalid")
	}
	dir := filepath.Join(t.TempDir(), "folder with spaces")
	args := adminHostArguments(dir, 12345)
	argv, err := windows.DecomposeCommandLine("host.exe " + args)
	if err != nil || len(argv) != 4 || argv[1] != filepath.Join(dir, "host.conf") || argv[2] != "--managed-parent" || argv[3] != "12345" {
		t.Fatalf("invalid managed host arguments: %v", err)
	}
}

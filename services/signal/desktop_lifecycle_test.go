package main

import (
	"encoding/json"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestSharingRequiresAccountForLegacyLANRequest(t *testing.T) {
	d := &desktopBridge{profilePath: filepath.Join(t.TempDir(), "profile")}
	var request desktopRequest
	if err := json.Unmarshal([]byte(`{"action":"share","lan":true}`), &request); err != nil {
		t.Fatal(err)
	}
	if _, err := d.action(request); err == nil || err.Error() != "请先登录账号" {
		t.Fatalf("legacy LAN request bypassed account requirement: %v", err)
	}
	if d.signal != nil || d.host != nil || d.sessionDir != "" {
		t.Fatal("unauthenticated sharing started a session")
	}
}

func TestTrayWindowLifetime(t *testing.T) {
	dir := t.TempDir()
	d := &desktopBridge{trayManaged: true, parentAlive: func() bool { return true }, profilePath: filepath.Join(dir, "profile"), sessionDir: dir, lastSeen: time.Now().Add(-time.Hour)}
	host := &managedChild{done: make(chan struct{})}
	d.host = host
	if _, e := d.action(desktopRequest{Action: "window-closed"}); e != nil {
		t.Fatal(e)
	}
	if d.host != host || d.shouldExit(time.Now()) {
		t.Fatal("closing view must keep the shared host and bridge alive")
	}
	if _, e := os.Stat(filepath.Join(dir, "stop")); !os.IsNotExist(e) {
		t.Fatal("closing view stopped sharing")
	}
	state, e := d.action(desktopRequest{Action: "tray-status"})
	if e != nil || state.(map[string]any)["phase"] != "sharing" {
		t.Fatalf("tray status: %v", e)
	}
	d.parentAlive = func() bool { return false }
	if !d.shouldExit(time.Now()) {
		t.Fatal("orphan bridge stays alive")
	}
}
func TestExplicitExitCannotBeCancelled(t *testing.T) {
	dir := t.TempDir()
	d := &desktopBridge{trayManaged: true, parentAlive: func() bool { return true }, profilePath: filepath.Join(dir, "profile"), sessionDir: dir}
	done := make(chan struct{})
	d.host = &managedChild{done: done}
	go func() {
		for {
			if _, e := os.Stat(filepath.Join(dir, "stop")); e == nil {
				close(done)
				return
			}
			time.Sleep(time.Millisecond)
		}
	}()
	if _, e := d.action(desktopRequest{Action: "shutdown"}); e != nil {
		t.Fatal(e)
	}
	if _, e := d.action(desktopRequest{Action: "status"}); e != nil {
		t.Fatal(e)
	}
	if !d.shouldExit(time.Now()) || d.host != nil {
		t.Fatal("poll cancelled exit or sharing was left alive")
	}
	if _, e := d.action(desktopRequest{Action: "start"}); e == nil {
		t.Fatal("new action accepted while exiting")
	}
}
func TestLegacyWindowLifetime(t *testing.T) {
	d := &desktopBridge{profilePath: filepath.Join(t.TempDir(), "profile"), lastSeen: time.Now()}
	if d.shouldExit(time.Now()) {
		t.Fatal("active legacy client expired")
	}
	if _, e := d.action(desktopRequest{Action: "window-closed"}); e != nil {
		t.Fatal(e)
	}
	if !d.shouldExit(time.Now().Add(4 * time.Second)) {
		t.Fatal("legacy close no longer exits")
	}
	d.closingAt = time.Time{}
	if !d.shouldExit(time.Now().Add(121 * time.Second)) {
		t.Fatal("legacy timeout lost")
	}
}
func TestShutdownRequiresLocalCapability(t *testing.T) {
	d := &desktopBridge{origin: "http://127.0.0.1:12345", token: secret()}
	for _, origin := range []string{"", "https://attacker.invalid", d.origin} {
		r := httptest.NewRequest("POST", d.origin+"/api", strings.NewReader(`{"action":"shutdown"}`))
		r.Header.Set("Origin", origin)
		if origin != d.origin {
			r.Header.Set("Authorization", "Bearer "+d.token)
		}
		w := httptest.NewRecorder()
		d.handler().ServeHTTP(w, r)
		if w.Code != 403 || d.exiting {
			t.Fatal("unauthorized shutdown accepted")
		}
	}
}

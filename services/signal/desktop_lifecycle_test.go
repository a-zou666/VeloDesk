package main

import (
	"encoding/json"
	"net/http"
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

func TestReconnectAndDisconnectIgnoreMissingOrStaleSession(t *testing.T) {
	deleteCalls := 0
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Method == "DELETE" && r.URL.Path == "/v1/session" {
			deleteCalls++
			http.Error(w, "Stale session", http.StatusConflict)
			return
		}
		http.NotFound(w, r)
	}))
	defer srv.Close()

	newBridge := func(handle, sessionID string) *desktopBridge {
		pair := &viewerPair{
			remote: &pinnedRemote{config: enrollmentConfig{Server: srv.URL}, client: srv.Client()},
			key:    secret(),
		}
		sessions := map[string]string{}
		if sessionID != "" {
			sessions[handle] = sessionID
		}
		return &desktopBridge{
			viewers:  map[string]*viewerPair{handle: pair},
			sessions: sessions,
		}
	}

	// 1. reconnect with no active session ID succeeds with 204 without calling DELETE.
	d1 := newBridge("h1", "")
	out1, err := d1.action(desktopRequest{Action: "reconnect", Handle: "h1"})
	if err != nil {
		t.Fatalf("reconnect without session id failed: %v", err)
	}
	res1 := out1.(map[string]any)
	if res1["status"] != 204 {
		t.Fatalf("expected status 204, got %v", res1["status"])
	}
	if deleteCalls != 0 {
		t.Fatalf("expected 0 DELETE calls for empty session id, got %d", deleteCalls)
	}
	if _, ok := d1.viewers["h1"]; !ok {
		t.Fatal("reconnect must keep viewer handle")
	}

	// 2. reconnect when DELETE /v1/session returns 409 succeeds with 204 and clears session id.
	d2 := newBridge("h2", "stale-id")
	out2, err := d2.action(desktopRequest{Action: "reconnect", Handle: "h2"})
	if err != nil {
		t.Fatalf("reconnect on 409 failed: %v", err)
	}
	res2 := out2.(map[string]any)
	if res2["status"] != 204 {
		t.Fatalf("expected status 204, got %v", res2["status"])
	}
	if deleteCalls != 1 {
		t.Fatalf("expected 1 DELETE call, got %d", deleteCalls)
	}
	if _, exists := d2.sessions["h2"]; exists {
		t.Fatal("expected session id to be cleared on reconnect")
	}
	if _, ok := d2.viewers["h2"]; !ok {
		t.Fatal("reconnect must keep viewer handle")
	}

	// 3. disconnect when DELETE /v1/session returns 409 succeeds with 204 and removes viewer + session.
	d3 := newBridge("h3", "stale-id")
	out3, err := d3.action(desktopRequest{Action: "disconnect", Handle: "h3"})
	if err != nil {
		t.Fatalf("disconnect on 409 failed: %v", err)
	}
	res3 := out3.(map[string]any)
	if res3["status"] != 204 {
		t.Fatalf("expected status 204, got %v", res3["status"])
	}
	if deleteCalls != 2 {
		t.Fatalf("expected 2 DELETE calls total, got %d", deleteCalls)
	}
	if _, exists := d3.sessions["h3"]; exists {
		t.Fatal("expected session id to be removed on disconnect")
	}
	if _, exists := d3.viewers["h3"]; exists {
		t.Fatal("expected viewer to be removed on disconnect")
	}
}

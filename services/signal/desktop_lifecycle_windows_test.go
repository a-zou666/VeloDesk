//go:build windows

package main

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
)

func TestInstallerShutdown(t *testing.T) {
	for _, legacy := range []bool{false, true} {
		t.Run(map[bool]string{false: "current", true: "legacy"}[legacy], func(t *testing.T) {
			dir := t.TempDir()
			unlock, e := lockDesktop(dir)
			if e != nil {
				t.Fatal(e)
			}
			var once sync.Once
			release := func() { once.Do(unlock) }
			defer release()
			token := secret()
			var actions []string
			server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
				if r.Header.Get("Authorization") != "Bearer "+token || r.Header.Get("Origin") != "http://"+r.Host || r.URL.Path != "/api" {
					t.Error("missing authenticated local request")
					http.Error(w, "", 403)
					return
				}
				var req desktopRequest
				json.NewDecoder(r.Body).Decode(&req)
				actions = append(actions, req.Action)
				if legacy && req.Action == "shutdown" {
					http.Error(w, "unknown action", 400)
					return
				}
				release()
				w.Write([]byte(`{"ok":true}`))
			}))
			defer server.Close()
			data, _ := json.Marshal(map[string]string{"url": server.URL + "/#" + token})
			os.WriteFile(filepath.Join(dir, "window.json"), data, 0600)
			marker := filepath.Join(dir, "profile.dat")
			os.WriteFile(marker, []byte("preserve-account"), 0600)
			if e = shutdownDesktop(dir); e != nil {
				t.Fatal(e)
			}
			expected := "shutdown"
			if legacy {
				expected += ",window-closed"
			}
			if strings.Join(actions, ",") != expected {
				t.Fatalf("unexpected actions %v", actions)
			}
			b, _ := os.ReadFile(marker)
			if string(b) != "preserve-account" {
				t.Fatal("profile modified")
			}
		})
	}
}
func TestInstallerRejectsInvalidWindowAddress(t *testing.T) {
	dir := t.TempDir()
	unlock, e := lockDesktop(dir)
	if e != nil {
		t.Fatal(e)
	}
	defer unlock()
	for _, address := range []string{"https://example.com/#" + secret(), "http://127.0.0.1:80/?x=1#" + secret(), "http://user@127.0.0.1:80/#" + secret(), "http://127.0.0.1:80/#bad"} {
		data, _ := json.Marshal(map[string]string{"url": address})
		os.WriteFile(filepath.Join(dir, "window.json"), data, 0600)
		if e := shutdownDesktop(dir); e == nil || e.Error() != "客户端地址无效" {
			t.Fatalf("invalid address not rejected: %v", e)
		}
	}
}
func TestInstallerNoRunningClient(t *testing.T) {
	if e := shutdownDesktop(t.TempDir()); e != nil {
		t.Fatal(e)
	}
}

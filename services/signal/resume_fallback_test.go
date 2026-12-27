package main

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"net"
	"net/http"
	"net/http/httptest"
	"net/url"
	"path/filepath"
	"sync"
	"testing"
	"time"
)

type resumeFallbackFixture struct {
	bridge *desktopBridge
	server *httptest.Server
	link   string
	key    string
	room   string
	counts map[string]int
	mu     sync.Mutex
	action func(*resumeFallbackFixture, registryRequest) (int, any)
}

func newResumeFallbackFixture(t *testing.T) *resumeFallbackFixture {
	t.Helper()
	key, room := secret(), secret()
	f := &resumeFallbackFixture{key: key, room: room, counts: map[string]int{}}
	f.server = httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path == "/v2/action" {
			var req registryRequest
			if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
				http.Error(w, err.Error(), http.StatusBadRequest)
				return
			}
			f.mu.Lock()
			f.counts[req.Action]++
			f.mu.Unlock()
			if f.action == nil {
				http.Error(w, "test action not configured", http.StatusInternalServerError)
				return
			}
			status, body := f.action(f, req)
			w.WriteHeader(status)
			if body != nil {
				_ = json.NewEncoder(w).Encode(body)
			}
			return
		}
		if r.URL.Path == "/v1/ice" {
			_ = json.NewEncoder(w).Encode(iceConfig{URLs: []string{"turn:127.0.0.1:3478?transport=udp"}, Username: "u", Password: "p", RdptRelay: []string{"127.0.0.1:3478"}})
			return
		}
		if r.URL.Path == "/v1/session" && r.Method == http.MethodDelete {
			f.mu.Lock()
			f.counts["delete"]++
			f.mu.Unlock()
			w.WriteHeader(http.StatusNotFound)
			return
		}
		if r.URL.Path == "/v1/resume" {
			w.WriteHeader(http.StatusUnauthorized)
			return
		}
		http.NotFound(w, r)
	}))
	t.Cleanup(f.server.Close)
	cert := f.server.Certificate()
	sum := sha256.Sum256(cert.Raw)
	port := f.server.Listener.Addr().(*net.TCPAddr).Port
	pin := hex.EncodeToString(sum[:])
	f.link = fmt.Sprintf("rdpplus://pair?host=127.0.0.1&port=%d&pin=%s&key=%s&room=%s", port, pin, url.QueryEscape(key), url.QueryEscape(room))
	remote := &pinnedRemote{config: enrollmentConfig{Server: f.server.URL, Pin: pin}, client: f.server.Client()}
	f.bridge = &desktopBridge{remote: remote, profilePath: filepath.Join(t.TempDir(), "profile.dat"), viewers: map[string]*viewerPair{}, sessions: map[string]string{}}
	return f
}

func (f *resumeFallbackFixture) count(action string) int {
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.counts[action]
}

func TestDesktopResumeDoesNotDeadlock(t *testing.T) {
	d := &desktopBridge{viewers: make(map[string]*viewerPair), sessions: make(map[string]string)}
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if !d.mu.TryLock() {
			t.Error("bridge mutex held during reconnect request")
		} else {
			d.mu.Unlock()
		}
		w.WriteHeader(http.StatusNoContent)
	}))
	defer server.Close()
	d.viewers["viewer"] = &viewerPair{remote: &pinnedRemote{config: enrollmentConfig{Server: server.URL}, client: server.Client()}}

	// Unprotected resume re-enters the viewer dispatcher as a reconnect.
	for name, dispatch := range map[string]func(desktopRequest) (any, error){"action": d.action, "handleAction": d.handleAction} {
		d.sessions["viewer"] = secret()
		done := make(chan error, 1)
		go func() {
			_, err := dispatch(desktopRequest{Action: "resume-connect", Handle: "viewer"})
			done <- err
		}()
		select {
		case err := <-done:
			if err != nil || d.sessions["viewer"] != "" {
				t.Fatalf("%s failed to reconnect: %v", name, err)
			}
		case <-time.After(2 * time.Second):
			t.Fatalf("%s deadlocked during resume", name)
		}
	}
}

func TestOwnerResumeMissingTicketFallsBackToFreshAdmission(t *testing.T) {
	owner := secret()
	vault := secret()
	fixture := newResumeFallbackFixture(t)
	fixture.action = func(f *resumeFallbackFixture, req registryRequest) (int, any) {
		switch req.Action {
		case "resume-connect":
			return http.StatusNotFound, map[string]string{"error": "stale"}
		case "owner-connect":
			box, _ := sealBox(vault, f.link)
			return http.StatusOK, map[string]string{"box": box, "accessTicket": secret()}
		default:
			return http.StatusNotFound, nil
		}
	}
	if err := saveProfile(fixture.bridge.profilePath, clientProfile{Token: secret(), Vault: vault}); err != nil {
		t.Fatal(err)
	}
	handle := secret()
	fixture.bridge.viewers[handle] = &viewerPair{remote: fixture.bridge.remote, key: fixture.key, room: fixture.room, ownerDevice: owner}
	oldSession := secret()
	fixture.bridge.sessions[handle] = oldSession
	out, err := fixture.bridge.handleAction(desktopRequest{Action: "resume-connect", Handle: handle, Device: owner, SessionID: oldSession})
	if err != nil {
		t.Fatalf("missing-ticket fallback failed: %v", err)
	}
	if out.(map[string]any)["freshAdmission"] != true || fixture.count("owner-connect") != 1 || fixture.count("delete") != 1 {
		t.Fatalf("unexpected fallback result=%v owner-connect=%d delete=%d", out, fixture.count("owner-connect"), fixture.count("delete"))
	}
}

func TestProtectedResumeQualityChangeNeverFreshAdmits(t *testing.T) {
	fixture := newResumeFallbackFixture(t)
	fixture.action = func(_ *resumeFallbackFixture, req registryRequest) (int, any) {
		return http.StatusNotFound, map[string]string{"error": "unexpected " + req.Action}
	}
	handle := secret()
	fixture.bridge.viewers[handle] = &viewerPair{remote: fixture.bridge.remote, key: fixture.key, room: fixture.room, ownerDevice: secret()}
	_, err := fixture.bridge.handleAction(desktopRequest{Action: "resume-connect", Handle: handle, Device: fixture.bridge.viewers[handle].ownerDevice, QualityChange: true})
	if err == nil || fixture.count("owner-connect") != 0 {
		t.Fatalf("quality change unexpectedly fresh-admitted: err=%v owner-connect=%d", err, fixture.count("owner-connect"))
	}
}

func TestGrantResumeFallsBackToFreshAdmission(t *testing.T) {
	grantID, grantToken, grantKey := secret(), secret(), secret()
	fixture := newResumeFallbackFixture(t)
	fixture.action = func(f *resumeFallbackFixture, req registryRequest) (int, any) {
		if req.Action != "grant-connect" {
			return http.StatusNotFound, map[string]string{"error": "unexpected " + req.Action}
		}
		box, _ := sealBox(grantKey, f.link)
		return http.StatusOK, map[string]string{"box": box, "accessTicket": secret()}
	}
	if err := saveProfile(fixture.bridge.profilePath, clientProfile{Token: secret(), Saved: []savedDevice{{Grant: grantID, Token: grantToken, Key: grantKey}}}); err != nil {
		t.Fatal(err)
	}
	handle := secret()
	fixture.bridge.viewers[handle] = &viewerPair{remote: fixture.bridge.remote, key: fixture.key, room: fixture.room, grant: grantID}
	out, err := fixture.bridge.handleAction(desktopRequest{Action: "resume-connect", Handle: handle})
	if err != nil {
		t.Fatalf("grant fallback failed: %v", err)
	}
	if out.(map[string]any)["freshAdmission"] != true || fixture.count("grant-connect") != 1 || fixture.bridge.viewers[handle].grant != grantID {
		t.Fatalf("unexpected grant fallback result=%v grant-connect=%d", out, fixture.count("grant-connect"))
	}
}

func TestOwnerResumeTransientFailureDoesNotFreshAdmit(t *testing.T) {
	owner, ticket, session := secret(), secret(), secret()
	fixture := newResumeFallbackFixture(t)
	fixture.action = func(_ *resumeFallbackFixture, req registryRequest) (int, any) {
		if req.Action == "resume-connect" {
			return http.StatusServiceUnavailable, map[string]string{"error": "temporary"}
		}
		return http.StatusNotFound, nil
	}
	if err := saveProfile(fixture.bridge.profilePath, clientProfile{Token: secret()}); err != nil {
		t.Fatal(err)
	}
	handle := secret()
	fixture.bridge.viewers[handle] = &viewerPair{remote: fixture.bridge.remote, key: fixture.key, room: fixture.room, ownerDevice: owner, accessTicket: ticket}
	fixture.bridge.sessions[handle] = session
	_, err := fixture.bridge.handleAction(desktopRequest{Action: "resume-connect", Handle: handle, Device: owner, SessionID: session})
	if err == nil || fixture.count("owner-connect") != 0 {
		t.Fatalf("transient resume unexpectedly fresh-admitted: err=%v owner-connect=%d", err, fixture.count("owner-connect"))
	}
}

func TestGuestResumeExpiredSessionIsTerminal(t *testing.T) {
	fixture := newResumeFallbackFixture(t)
	fixture.action = func(_ *resumeFallbackFixture, _ registryRequest) (int, any) { return http.StatusNotFound, nil }
	handle := secret()
	fixture.bridge.viewers[handle] = &viewerPair{remote: fixture.bridge.remote, key: fixture.key, room: fixture.room, accessTicket: secret()}
	fixture.bridge.sessions[handle] = secret()
	_, err := fixture.bridge.handleAction(desktopRequest{Action: "resume-connect", Handle: handle, SessionID: secret()})
	if err == nil || err.Error() != expiredGuestResumeMessage {
		t.Fatalf("unexpected guest expiry error: %v", err)
	}
}

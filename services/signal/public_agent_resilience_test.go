package main

import (
	"context"
	"crypto/tls"
	"errors"
	"net/http"
	"net/http/httptest"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

// resilienceHub is a TLS public hub whose replies can be switched to 503 to simulate an outage.
func resilienceHub(t *testing.T) (*publicHub, *pinnedRemote, string, *atomic.Bool) {
	t.Helper()
	cert, pin, err := certificate()
	if err != nil {
		t.Fatal(err)
	}
	reg, err := loadRegistry(filepath.Join(t.TempDir(), "accounts.json"))
	if err != nil {
		t.Fatal(err)
	}
	enrollment := secret()
	hub := &publicHub{registry: reg, config: publicConfig{PublicIP: "203.0.113.7", PublicIPv6: "2001:db8::7", TurnPort: 3478, EnrollmentToken: enrollment, TurnSecret: secret()}, rooms: make(map[string]*publicRoom)}
	outage := &atomic.Bool{}
	inner := hub.handler()
	server := httptest.NewUnstartedServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if outage.Load() {
			http.Error(w, "maintenance", 503)
			return
		}
		inner.ServeHTTP(w, r)
	}))
	server.TLS = &tls.Config{Certificates: []tls.Certificate{cert}}
	server.StartTLS()
	t.Cleanup(server.Close)
	remote, err := newPinnedRemote(enrollmentConfig{Server: server.URL, Pin: pin, EnrollmentToken: enrollment})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(remote.client.CloseIdleConnections)
	return hub, remote, enrollment, outage
}

func forgetRooms(hub *publicHub) {
	hub.mu.Lock()
	hub.rooms = make(map[string]*publicRoom)
	hub.mu.Unlock()
}

// A server restart (or a PC that slept past the 90 s lease) used to end sharing for good:
// the agent now registers a new room and keeps serving the host.
func TestPublicAgentReplacesForgottenRoom(t *testing.T) {
	hub, remote, enrollment, outage := resilienceHub(t)
	dir := t.TempDir()
	lost := 0
	agent := &publicAgent{remote: remote, pairKey: secret(), localToken: secret(), offers: map[string]string{}, enrollToken: enrollment,
		directory: dir, linkQuery: url.Values{"host": {"example"}}, roomLost: func() { lost++ }}
	if err := agent.register(); err != nil {
		t.Fatal(err)
	}
	local := func(method, path string) *httptest.ResponseRecorder {
		req := httptest.NewRequest(method, path, nil)
		req.Header.Set("Authorization", "Bearer "+agent.localToken)
		out := httptest.NewRecorder()
		agent.handler().ServeHTTP(out, req)
		return out
	}
	if out := local("GET", "/v1/pending"); out.Code != 204 {
		t.Fatal("fresh room", out.Code)
	}
	old := agent.current().Room
	if link, _ := agent.link(); !strings.Contains(link, "relay=1") {
		t.Fatal("public pairing did not require the relay", link)
	}
	ice := local("GET", "/v1/ice")
	if ice.Code != http.StatusOK || !strings.Contains(ice.Body.String(), "\nrelay\nrdpt-relay 203.0.113.7:3478\nrdpt-relay [2001:db8::7]:3478\n") || strings.Contains(ice.Body.String(), "stun:") {
		t.Fatal("public agent did not return relay-only ICE settings", ice.Code, ice.Body.String())
	}
	forgetRooms(hub)
	if out := local("GET", "/v1/pending"); out.Code != 404 || lost != 1 {
		t.Fatal("forgotten room not reported", out.Code, lost)
	}
	// An outage while renewing is not fatal and keeps the old registration.
	outage.Store(true)
	if err := agent.renew(); err != nil || agent.current().Room != old {
		t.Fatal("outage ended sharing", err)
	}
	outage.Store(false)
	if err := agent.renew(); err != nil {
		t.Fatal(err)
	}
	fresh := agent.current().Room
	if fresh != old || len(fresh) != 43 {
		t.Fatal("room not reused", fresh, old)
	}
	// An active room cannot be hijacked by another registration asking for the same room ID.
	other := &publicAgent{remote: remote, pairKey: secret(), localToken: secret(), offers: map[string]string{}, enrollToken: enrollment,
		registration: registration{Room: old}}
	if err := other.register(); err != nil {
		t.Fatal(err)
	}
	if other.current().Room == old || len(other.current().Room) != 43 {
		t.Fatal("active room was hijacked", other.current().Room)
	}
	pairing, _ := os.ReadFile(filepath.Join(dir, "pairing.txt"))
	if !strings.Contains(string(pairing), url.QueryEscape(fresh)) {
		t.Fatal("pairing link not updated", string(pairing))
	}
	// Clients reach the new room with the same pairing key.
	nonce, sdp := secret(), "v=0\r\ns=after-restart\r\n"
	code, id, err := remote.request("POST", "/v1/offer?room="+fresh, clientCapability(agent.pairKey), sealSDP(agent.pairKey, "offer", nonce, sdp))
	if err != nil || code != 201 {
		t.Fatal("offer to new room", code, err)
	}
	if out := local("GET", "/v1/pending"); out.Code != 200 || out.Body.String() != id+"\n"+sdp {
		t.Fatal("host did not receive offer after re-registration", out.Code)
	}
	// A revoked enrollment credential is the one case that stops sharing.
	hub.config.EnrollmentToken = secret()
	forgetRooms(hub)
	var fatal agentFatal
	if err := agent.renew(); !errors.As(err, &fatal) {
		t.Fatal("revoked credential not fatal", err)
	}
}

// Device publishing retries outages and forgotten rooms, and stops only when the device
// credential is revoked.
func TestDiscoveryAgentRetriesUntilCredentialRevoked(t *testing.T) {
	hub, remote, enrollment, outage := resilienceHub(t)
	dir := t.TempDir()
	agent := &publicAgent{remote: remote, pairKey: secret(), localToken: secret(), offers: map[string]string{}, enrollToken: enrollment, linkQuery: url.Values{"host": {"example"}}}
	if err := agent.register(); err != nil {
		t.Fatal(err)
	}
	profilePath := filepath.Join(dir, "profile.dat")
	discovery := &discoveryAgent{remote: remote, profile: clientProfile{Name: "Resilience PC"}, profilePath: profilePath, directory: dir,
		current: agent.link, retry: 20 * time.Millisecond, roomLost: func() { go agent.renew() }}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	result := make(chan error, 1)
	go func() { result <- discovery.run(ctx) }()
	publishedRoom := func() string {
		hub.registry.mu.Lock()
		defer hub.registry.mu.Unlock()
		for _, p := range hub.registry.online {
			return p.Room
		}
		return ""
	}
	waitFor := func(what string, ok func() bool) {
		t.Helper()
		for deadline := time.Now().Add(15 * time.Second); time.Now().Before(deadline); time.Sleep(20 * time.Millisecond) {
			select {
			case err := <-result:
				t.Fatalf("%s: discovery stopped: %v", what, err)
			default:
			}
			if ok() {
				return
			}
		}
		t.Fatal(what)
	}
	first := agent.current().Room
	waitFor("first publish", func() bool { return publishedRoom() == first })
	outage.Store(true)
	time.Sleep(4 * time.Second) // spans at least one 3 s publish cycle during the outage
	outage.Store(false)
	forgetRooms(hub)
	waitFor("publish after server restart", func() bool {
		return hub.lookup(first) != nil && publishedRoom() == first && agent.current().Room == first
	})
	profile, err := readProfile(profilePath)
	if err != nil || profile.Device == "" {
		t.Fatal("device binding not saved", err)
	}
	hub.registry.mu.Lock()
	delete(hub.registry.disk.Devices, profile.Device)
	hub.registry.mu.Unlock()
	select {
	case err := <-result:
		if !credentialRejected(err) {
			t.Fatal("unexpected stop reason", err)
		}
	case <-time.After(15 * time.Second):
		t.Fatal("revoked device kept publishing")
	}
}

func TestUnexpectedStopReason(t *testing.T) {
	dir := t.TempDir()
	if got := unexpectedStopReason(dir); got != "后台程序已退出" {
		t.Fatal(got)
	}
	os.WriteFile(filepath.Join(dir, "rdpplus-signal.exe.log"), []byte("Public pairing ready\nDevice sharing stopped: 设备授权已失效 (403)\n"), 0600)
	if got := unexpectedStopReason(dir); !strings.Contains(got, "重新登录") {
		t.Fatal(got)
	}
}

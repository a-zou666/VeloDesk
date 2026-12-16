package main

import (
	"crypto/tls"
	"encoding/json"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestDiagLogEndpoint(t *testing.T) {
	token := secret()
	dir := t.TempDir()
	hub := &publicHub{config: publicConfig{EnrollmentToken: token}, stateDir: dir, rooms: make(map[string]*publicRoom)}
	request := func(method, path, bearer, body string) *httptest.ResponseRecorder {
		t.Helper()
		req := httptest.NewRequest(method, path, strings.NewReader(body))
		if bearer != "" {
			req.Header.Set("Authorization", "Bearer "+bearer)
		}
		rec := httptest.NewRecorder()
		hub.handler().ServeHTTP(rec, req)
		return rec
	}
	if out := request(http.MethodPost, "/v1/diag-log", "", `{"source":"desktop","device":"device-1","lines":["failed 203.0.113.7 via 2001:db8::1"]}`); out.Code != http.StatusUnauthorized {
		t.Fatalf("unauthorized POST: %d", out.Code)
	}
	if out := request(http.MethodPost, "/v1/diag-log", token, `{"source":"desktop","device":"device-1","lines":["failed 203.0.113.7 via 2001:db8::1"]}`); out.Code != http.StatusNoContent {
		t.Fatalf("authorized POST: %d %s", out.Code, out.Body.String())
	}
	out := request(http.MethodGet, "/v1/diag-log?lines=10", token, "")
	if out.Code != http.StatusOK {
		t.Fatalf("GET: %d %s", out.Code, out.Body.String())
	}
	if strings.Contains(out.Body.String(), "203.0.113.7") || strings.Contains(out.Body.String(), "2001:db8::1") || !strings.Contains(out.Body.String(), "x.x.x.x") || !strings.Contains(out.Body.String(), "x:x") {
		t.Fatalf("unexpected scrubbed log: %s", out.Body.String())
	}
	if _, err := os.Stat(filepath.Join(dir, "diag-logs", "diag-"+time.Now().UTC().Format("20060102")+".log")); err != nil {
		t.Fatal(err)
	}
}

func TestSDPAuthentication(t *testing.T) {
	context := strings.Repeat("A", 43)
	sdp := "v=0\r\ns=test\r\n"
	sealed := sealSDP("test-key", "offer", context, sdp)
	if sealed != "rp1:"+context+":K7T6PbLMz-T_5pptmZ2ERJ_IbiBtV0di-tTmSnZmdds\n"+sdp {
		t.Fatal("cross-platform golden changed")
	}
	if plain, _, err := openSDP("test-key", "offer", context, sealed); err != nil || plain != sdp {
		t.Fatal(err)
	}
	for _, sample := range []struct{ key, purpose, context, body string }{
		{"wrong", "offer", context, sealed}, {"test-key", "answer", context, sealed},
		{"test-key", "offer", strings.Repeat("B", 43), sealed}, {"test-key", "offer", context, sealed + "a"},
	} {
		if _, _, err := openSDP(sample.key, sample.purpose, sample.context, sample.body); err == nil {
			t.Fatal("tampered SDP accepted")
		}
	}
}
func TestPublicBridgeAndRoomIsolation(t *testing.T) {
	cert, pin, err := certificate()
	if err != nil {
		t.Fatal(err)
	}
	enrollment := secret()
	hub := &publicHub{config: publicConfig{PublicIP: "203.0.113.10", TurnPort: 3478, EnrollmentToken: enrollment, TurnSecret: secret()}, rooms: make(map[string]*publicRoom)}
	server := httptest.NewUnstartedServer(hub.handler())
	server.TLS = &tls.Config{Certificates: []tls.Certificate{cert}}
	server.StartTLS()
	defer server.Close()
	remote, err := newPinnedRemote(enrollmentConfig{Server: server.URL, Pin: pin, EnrollmentToken: enrollment})
	if err != nil {
		t.Fatal(err)
	}
	defer remote.client.CloseIdleConnections()
	call := func(method, path, token, body string) (int, string) {
		t.Helper()
		code, response, err := remote.request(method, path, token, body)
		if err != nil {
			t.Fatal(err)
		}
		return code, response
	}
	if code, _ := call("POST", "/v1/register", "wrong", "{}"); code != 401 {
		t.Fatal(code)
	}
	pair := secret()
	body, _ := json.Marshal(map[string]string{"clientToken": clientCapability(pair)})
	code, response := call("POST", "/v1/register", enrollment, string(body))
	if code != 201 {
		t.Fatal(code)
	}
	var registration registration
	json.Unmarshal([]byte(response), &registration)
	agent := &publicAgent{remote: remote, registration: registration, pairKey: pair, localToken: secret(), offers: make(map[string]string)}
	local := func(method, path, body string) *httptest.ResponseRecorder {
		req := httptest.NewRequest(method, path, strings.NewReader(body))
		req.Header.Set("Authorization", "Bearer "+agent.localToken)
		out := httptest.NewRecorder()
		agent.handler().ServeHTTP(out, req)
		return out
	}
	roomQuery := "?room=" + registration.Room
	clientToken := clientCapability(pair)
	if code, _ := call("GET", "/h/v1/pending"+roomQuery, clientToken, ""); code != 401 {
		t.Fatal("client used host role", code)
	}
	if code, _ := call("POST", "/v1/offer"+roomQuery, clientToken, "v=0"); code != 400 {
		t.Fatal("unsigned offer accepted", code)
	}
	nonce := secret()
	sdp := "v=0\r\ns=offer\r\n"
	code, id := call("POST", "/v1/offer"+roomQuery, clientToken, sealSDP(pair, "offer", nonce, sdp))
	if code != 201 {
		t.Fatal(code)
	}
	if out := local("GET", "/v1/pending", ""); out.Code != 200 || out.Body.String() != id+"\n"+sdp {
		t.Fatal(out.Code, out.Body.String())
	}
	if out := local("PUT", "/v1/answer?id="+id, "v=0\r\ns=answer\r\n"); out.Code != 204 {
		t.Fatal(out.Code)
	}
	code, sealed := call("GET", "/v1/answer"+roomQuery+"&id="+id, clientToken, "")
	if _, _, err := openSDP(pair, "answer", id, sealed); code != 200 || err != nil {
		t.Fatal("answer authentication", code, err)
	}
	code, iceBody := call("GET", "/v1/ice"+roomQuery, clientToken, "")
	if code != 200 {
		t.Fatal(code)
	}
	var ice iceConfig
	json.Unmarshal([]byte(iceBody), &ice)
	if _, ok := hub.turnAuth(ice.Username, "rdpplus", nil); !ok {
		t.Fatal("valid TURN username rejected")
	}
	if out := local("GET", "/v1/ice", ""); out.Code != 200 || !strings.HasPrefix(out.Body.String(), "rdpplus-ice-v1\nturn:") {
		t.Fatal("native TURN config", out.Code)
	}
	// Takeover still uses the client capability plus host-side signature/replay checks.
	roomBroker := hub.rooms[registration.Room].broker
	roomBroker.mu.Lock()
	roomBroker.lastOffer = time.Time{}
	roomBroker.mu.Unlock()
	newSDP := "v=0\r\ns=takeover\r\n"
	if code, _ := call("POST", "/v1/offer"+roomQuery, "wrong", sealSDP(pair, "offer", secret(), newSDP)); code != 401 {
		t.Fatal("unauthorized public takeover accepted", code)
	}
	code, newID := call("POST", "/v1/offer"+roomQuery, clientToken, sealSDP(pair, "offer", secret(), newSDP))
	if code != 201 || newID == id {
		t.Fatal("public takeover failed", code)
	}
	if out := local("GET", "/v1/pending", ""); out.Code != 200 || out.Body.String() != newID+"\n"+newSDP {
		t.Fatal("takeover did not authenticate at host", out.Code)
	}
	if code, _ := call("DELETE", "/v1/session"+roomQuery+"&id="+id, clientToken, ""); code != 409 {
		t.Fatal("old public client deleted takeover", code)
	}
	id = newID
	if code, _ := call("DELETE", "/v1/session"+roomQuery+"&id="+id, clientToken, ""); code != 204 {
		t.Fatal(code)
	}
	// A server replaying an old signed offer under a new exchange must be rejected.
	roomBroker.mu.Lock()
	roomBroker.lastOffer = time.Time{}
	roomBroker.mu.Unlock()
	code, _ = call("POST", "/v1/offer"+roomQuery, clientToken, sealSDP(pair, "offer", nonce, sdp))
	if code != 201 {
		t.Fatal(code)
	}
	if out := local("GET", "/v1/pending", ""); out.Code != 403 {
		t.Fatal("replay accepted", out.Code)
	}
	if code, _ := call("DELETE", "/h/v1/unregister"+roomQuery, registration.HostToken, ""); code != 204 {
		t.Fatal(code)
	}
	if _, ok := hub.turnAuth(ice.Username, "rdpplus", nil); ok {
		t.Fatal("revoked room authorized TURN")
	}
	if code, _ := call("GET", "/v1/ice"+roomQuery, clientToken, ""); code != 404 {
		t.Fatal("stale room accepted", code)
	}
}
func TestTURNPrivatePeersDenied(t *testing.T) {
	for _, ip := range []string{"127.0.0.1", "10.0.0.1", "172.17.1.29", "192.168.1.1", "169.254.169.254", "100.100.100.200", "::1", "224.0.0.1", "0.0.0.0", "255.255.255.255"} {
		if publicPeer(nil, net.ParseIP(ip)) {
			t.Fatal("unsafe peer", ip)
		}
	}
	if !publicPeer(nil, net.ParseIP("203.0.113.10")) {
		t.Fatal("public peer rejected")
	}
}
func TestPublicNoClientLeaseExtension(t *testing.T) {
	hub := &publicHub{rooms: map[string]*publicRoom{"room": {broker: &broker{token: "client"}, hostToken: "host", expires: time.Now().Add(-time.Second)}}}
	req := httptest.NewRequest(http.MethodGet, "/v1/ice?room=room", nil)
	req.Header.Set("Authorization", "Bearer client")
	out := httptest.NewRecorder()
	hub.handler().ServeHTTP(out, req)
	if out.Code != 404 {
		t.Fatal(out.Code)
	}
}

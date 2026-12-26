package main

import (
	"context"
	"encoding/json"
	"net/http/httptest"
	"sync"
	"testing"
	"time"
)

func verifyAdmissionResponse(t *testing.T, e *enrolledHost, result map[string]any) string {
	t.Helper()
	ticket, _ := result["accessTicket"].(string)
	deadline, _ := result["expiresAt"].(float64)
	ttl := int64(deadline) - time.Now().Unix()
	if len(ticket) != 43 || ttl < 28 || ttl > 30 || result["revision"] != float64(e.revision) {
		t.Fatalf("invalid admission fields: ticket length=%d ttl=%d revision=%v", len(ticket), ttl, result["revision"])
	}
	data, err := json.Marshal(result["ice"])
	if err != nil {
		t.Fatal(err)
	}
	var ice iceConfig
	if err = json.Unmarshal(data, &ice); err != nil {
		t.Fatal(err)
	}
	if len(ice.URLs) != 1 || len(ice.RdptRelay) != 1 || ice.RdptRelay[0] != "203.0.113.10:3478" || ice.URLs[0] != "turn:"+ice.RdptRelay[0]+"?transport=udp" || ice.Username == "" || ice.Password == "" {
		t.Fatal("expected one authenticated UDP endpoint shared by RDPT and TURN")
	}
	if _, ok := e.hub.turnAuth(ice.Username, "rdpplus", nil); !ok {
		t.Fatal("invalid TURN credentials")
	}
	return ticket
}

func TestAdmissionOwnerRevokedDuringExchange(t *testing.T) {
	e := newEnrolledHost(t)
	e.register(t, e.credential, 201)
	e.publish(t, e.deviceToken)
	ownerConnect := registryRequest{Action: "owner-connect", Device: e.device}
	e.action(t, e.other, ownerConnect, 403)
	status := e.action(t, e.owner, registryRequest{Action: "host-status", Device: e.device}, 200)
	if status["enabled"] != true || status["ready"] != true {
		t.Fatal("owner sees offline host")
	}
	result := e.action(t, e.owner, ownerConnect, 200)
	if result["device"] != e.device || result["name"] != "Lab PC" || result["box"] != "owner-box" {
		t.Fatal("owner lost pairing information")
	}
	ticket := verifyAdmissionResponse(t, e, result)
	stale := verifyAdmissionResponse(t, e, e.action(t, e.owner, ownerConnect, 200))
	if stale == ticket {
		t.Fatal("ticket reused")
	}
	query := "?room=" + e.room.Room
	call := func(method, path, body, key string) *httptest.ResponseRecorder {
		return signalRequest(context.Background(), e.hub, method, path, clientCapability(e.pair), body, key, false)
	}
	offer := sealSDP(e.pair, "offer", secret(), "v=0\r\ns=offer\r\n")
	denied := func(out *httptest.ResponseRecorder) {
		t.Helper()
		if out.Code != 401 && out.Code != 403 && out.Code != 404 {
			t.Fatalf("expected admission denial, got %d", out.Code)
		}
	}
	denied(call("POST", "/v1/offer"+query, offer, ""))
	denied(call("POST", "/v1/offer"+query, offer, secret()))
	if out := call("POST", "/v1/offer"+query, "unsigned", ticket); out.Code != 400 {
		t.Fatalf("bad SDP: %d", out.Code)
	}
	out := call("POST", "/v1/offer"+query, offer, ticket)
	if out.Code != 201 {
		t.Fatalf("signed offer after invalid SDP: %d", out.Code)
	}
	id := out.Body.String()
	if !validRoomID(id) {
		t.Fatal("invalid exchange ID")
	}
	denied(call("POST", "/v1/offer"+query, offer, ticket))
	path := "/v1/answer" + query + "&id=" + id
	denied(call("GET", path, "", stale))
	if out := call("GET", path, "", ticket); out.Code != 204 {
		t.Fatalf("bound ticket: %d", out.Code)
	}
	disabled := e.action(t, e.owner, registryRequest{Action: "host-disable", Device: e.device, Revision: e.revision}, 200)
	if disabled["enabled"] != false || disabled["revision"].(float64) <= float64(e.revision) {
		t.Fatal("disable did not advance revision")
	}
	denied(call("GET", path, "", ticket))
	denied(call("POST", "/v1/offer"+query, offer, stale))
	denied(signalRequest(context.Background(), e.hub, "PUT", "/h/v1/lease"+query, e.room.HostToken, "", "", false))
	if e.hub.lookup(e.room.Room) != nil {
		t.Fatal("room still active")
	}
	restored, err := loadRegistry(e.hub.registry.path)
	if err != nil {
		t.Fatal(err)
	}
	e.hub.registry = restored
	e.register(t, e.credential, 401)
}

func TestAdmissionAtomicSingleUseAndExpiry(t *testing.T) {
	r, err := loadRegistry("")
	if err != nil {
		t.Fatal(err)
	}
	room, device := secret(), "123456789"
	r.disk.Devices[device] = &deviceRecord{ID: device, HostEnabled: true, Revision: 4, Owner: "owner"}
	issue := func() string {
		r.mu.Lock()
		defer r.mu.Unlock()
		token, _, err := r.issueAdmissionLocked(device, room, 4, "owner", "owner")
		if err != nil {
			t.Fatal(err)
		}
		return token
	}
	expired := issue()
	r.admissions[tokenHash(expired)].Expires = time.Now().Add(-time.Millisecond)
	if _, ok := r.reserveAdmission(room, expired); ok {
		t.Fatal("expired admission")
	}
	ticket := issue()
	if _, ok := r.reserveAdmission(secret(), ticket); ok {
		t.Fatal("wrong room")
	}
	var wg sync.WaitGroup
	results := make(chan bool, 128)
	start := make(chan struct{})
	for i := 0; i < cap(results); i++ {
		wg.Add(1)
		go func() { defer wg.Done(); <-start; _, ok := r.reserveAdmission(room, ticket); results <- ok }()
	}
	close(start)
	wg.Wait()
	close(results)
	accepted := 0
	for ok := range results {
		if ok {
			accepted++
		}
	}
	if accepted != 1 {
		t.Fatalf("ticket accepted %d times", accepted)
	}
	id := secret()
	if !r.bindAdmission(room, ticket, id) || !r.validateExchangeAdmission(room, ticket, id) || r.validateExchangeAdmission(room, ticket, secret()) {
		t.Fatal("exchange ownership")
	}
	r.disk.Devices[device].Revision++
	if r.validateExchangeAdmission(room, ticket, id) {
		t.Fatal("stale revision authorized")
	}
}

package main

import (
	"context"
	"net/http"
	"net/http/httptest"
	"net/url"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestDesktopAdmissionQualityAndLogout(t *testing.T) {
	e := newEnrolledHost(t)
	e.register(t, e.credential, 201)
	e.publish(t, e.deviceToken)
	r := e.hub.registry
	ticket := verifyAdmissionResponse(t, e, e.action(t, e.owner, registryRequest{Action: "owner-connect", Device: e.device}, 200))
	srv := httptest.NewServer(e.hub.handler())
	defer srv.Close()
	remote := &pinnedRemote{config: enrollmentConfig{Server: srv.URL}, client: srv.Client()}
	pair := &viewerPair{remote: remote, ownerDevice: e.device, key: e.pair, room: e.room.Room, accessTicket: ticket}
	handle := secret()
	d := &desktopBridge{remote: remote, profilePath: filepath.Join(t.TempDir(), "profile.dat"),
		viewers: map[string]*viewerPair{handle: pair}, sessions: map[string]string{}}
	if err := saveProfile(d.profilePath, clientProfile{Token: e.owner}); err != nil {
		t.Fatal(err)
	}
	call := func(action string) {
		t.Helper()
		_, err := d.handleAction(desktopRequest{Action: action, Device: e.device, Handle: handle, SessionID: d.sessions[handle], SDP: "v=0\r\n"})
		if err != nil {
			t.Fatalf("%s failed: %v", action, err)
		}
	}
	call("offer")
	id := d.sessions[handle]
	b := e.hub.lookup(e.room.Room).broker
	b.mu.Lock()
	b.active.created = time.Now().Add(-4 * time.Hour)
	b.active.answer = sealSDP(pair.key, "answer", id, "v=0\r\n")
	b.lastOffer = time.Time{}
	b.mu.Unlock()
	r.mu.Lock()
	r.admissions[tokenHash(ticket)].Expires = time.Now().Add(-time.Hour)
	r.sweepAdmissionsLocked(e.hub, time.Now())
	r.mu.Unlock()
	call("answer")
	call("viewer-info")
	resume := registryRequest{Action: "resume-connect", Device: e.device, SessionID: id}
	otherLogin := secret()
	r.mu.Lock()
	r.disk.Logins[tokenHash(otherLogin)] = loginRecord{User: "owner", Expires: time.Now().Add(time.Hour).Unix()}
	r.mu.Unlock()
	e.action(t, otherLogin, resume, 401)
	spare := verifyAdmissionResponse(t, e, e.action(t, e.owner, resume, 200))
	call("resume-connect")
	call("offer")
	if d.sessions[handle] == id || d.viewers[handle].accessTicket == ticket {
		t.Fatal("resume did not rotate admission and exchange")
	}
	for _, stale := range []string{ticket, spare} {
		if out := signalRequest(context.Background(), e.hub, "GET", "/v1/ice?room="+pair.room, clientCapability(pair.key), "", stale, false); out.Code != 403 {
			t.Fatalf("obsolete admission returned %d", out.Code)
		}
	}
	e.action(t, otherLogin, registryRequest{Action: "logout"}, 200)
	call("viewer-info")
	e.action(t, e.owner, registryRequest{Action: "logout"}, 200)
	if e.hub.lookup(pair.room) != nil {
		t.Fatal("logout left owner's active room alive")
	}
	if _, err := d.handleAction(desktopRequest{Action: "viewer-info", Handle: handle}); err == nil {
		t.Fatal("logged out admission refreshed ICE")
	}
}

func TestGrantRevocationPreservesUnattendedEnrollment(t *testing.T) {
	e := newEnrolledHost(t)
	e.register(t, e.credential, 201)
	pin := digits(6)
	e.publishPIN(t, e.deviceToken, pin)
	r := e.hub.registry
	p := r.online[e.device]
	guest := e.action(t, "", registryRequest{Action: "resolve", Device: e.device, Code: pin, Remember: true}, 200)
	// Check and consume each admission at issuance, before the next
	// publication runs an unrelated bcrypt verification.
	exercise := func(result map[string]any) {
		t.Helper()
		ticket := verifyAdmissionResponse(t, e, result)
		b := e.hub.lookup(p.Room).broker
		b.lastOffer = time.Time{}
		request := func(method, path, body string, want int) string {
			t.Helper()
			out := signalRequest(context.Background(), e.hub, method, path, clientCapability(e.pair), body, ticket, false)
			if out.Code != want {
				t.Fatalf("holder status=%d want=%d", out.Code, want)
			}
			return out.Body.String()
		}
		session := request("POST", "/v1/offer?room="+p.Room, sealSDP(e.pair, "offer", secret(), "v=0\r\n"), 201)
		r.admissions[tokenHash(ticket)].Expires = time.Now().Add(-time.Hour)
		request("GET", "/v1/ice?room="+p.Room, "", 200)
		request("POST", "/v1/resume?room="+p.Room+"&id="+secret(), "", 403)
		request("POST", "/v1/resume?room="+p.Room+"&id="+session, "", 200)
	}
	exercise(guest)
	id, holder := guest["grant"].(string), guest["grantToken"].(string)
	e.action(t, e.deviceToken, registryRequest{Action: "publish", AuthVersion: 2, Device: e.device, Room: p.Room, Revision: e.revision,
		Box: p.Box, GuestBox: p.GuestBox, Salt: p.Salt, Proof: p.Proof, GrantBoxes: map[string]string{id: secret()}}, 200)
	grant := e.action(t, "", registryRequest{Action: "grant-connect", Grant: id, GrantToken: holder}, 200)
	exercise(grant)
	e.action(t, "", registryRequest{Action: "grant-revoke", Grant: id, GrantToken: holder}, 200)
	if e.hub.lookup(p.Room) != nil || len(r.admissions) != 0 || len(r.grantBoxes) != 0 || r.grantBytes != 0 {
		t.Fatal("revocation left room, admission or ciphertext")
	}
	restored, err := loadRegistry(r.path)
	if err != nil {
		t.Fatal(err)
	}
	e.hub.registry = restored
	if d := restored.disk.Devices[e.device]; !d.HostEnabled || d.Revision != e.revision || d.GrantRevision != 1 {
		t.Fatal("grant change invalidated enrollment or failed to persist")
	}
	e.register(t, e.credential, 201)
	e.publish(t, e.credential)
	e.action(t, e.owner, registryRequest{Action: "revoke-all", Device: e.device}, 200)
	e.register(t, e.credential, 201)
	if e.room.Room == p.Room || restored.disk.Devices[e.device].GrantRevision != 2 {
		t.Fatal("owner revoke-all failed to rotate grant revision and room")
	}
}

func TestDesktopAnswerPreferenceAndSnapshot(t *testing.T) {
	observed := make(chan string, 4)
	ticket := secret()
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Header.Get("X-VeloDesk-Access") != ticket {
			t.Error("request lost its captured admission")
		}
		observed <- r.Header.Get("Prefer")
		w.WriteHeader(204)
	}))
	defer srv.Close()
	pair := &viewerPair{remote: &pinnedRemote{config: enrollmentConfig{Server: srv.URL}, client: srv.Client()}, key: secret(), accessTicket: ticket}
	handle := secret()
	d := &desktopBridge{origin: "http://localhost", token: secret(), viewers: map[string]*viewerPair{handle: pair}, sessions: map[string]string{handle: secret()}}
	for _, pref := range []string{"wait=5", "wait=99", "wait=5, other"} {
		req := httptest.NewRequest("POST", d.origin+"/api", strings.NewReader("{\"action\":\"answer\",\"handle\":\""+handle+"\"}"))
		req.Header.Set("Origin", d.origin)
		req.Header.Set("Authorization", "Bearer "+d.token)
		req.Header.Set("Prefer", pref)
		out := httptest.NewRecorder()
		d.handler().ServeHTTP(out, req)
		if out.Code != 200 {
			t.Fatalf("answer status=%d", out.Code)
		}
		if got := <-observed; (pref == "wait=5" && got != pref) || (pref != "wait=5" && got != "") {
			t.Fatal("unvalidated or missing answer preference")
		}
	}
	upload := pair.request
	pair.accessTicket = secret()
	if code, _, err := upload("POST", "/v1/diag-log", ""); err != nil || code != 204 || <-observed != "" {
		t.Fatal("diagnostic context changed after capture")
	}
}

func TestPublicAgentReplayWindowRotation(t *testing.T) {
	hub, remote, enrollment, _ := resilienceHub(t)
	a := &publicAgent{remote: remote, pairKey: secret(), localToken: secret(), enrollToken: enrollment, linkQuery: url.Values{"host": {"localhost"}}}
	if err := a.register(); err != nil {
		t.Fatal(err)
	}
	old, key := a.current(), a.pairKey
	for i := 0; i < 256; i++ {
		a.offers[secret()] = secret()
	}
	b := hub.lookup(old.Room).broker
	nonce := secret()
	status, _ := b.offer(sealSDP(key, "offer", nonce, "v=0\r\n"), nil)
	if status != 201 {
		t.Fatal("offer failed")
	}
	if err := a.renew(); err != nil || a.current() != old {
		t.Fatal("interrupted active exchange")
	}
	req := httptest.NewRequest("GET", "/v1/pending", nil)
	req.Header.Set("Authorization", "Bearer "+a.localToken)
	out := httptest.NewRecorder()
	a.handler().ServeHTTP(out, req)
	if out.Code != 200 || len(a.offers) != 257 {
		t.Fatalf("257th offer status=%d", out.Code)
	}
	b.mu.Lock()
	b.active = nil
	b.mu.Unlock()
	if err := a.renew(); err != nil {
		t.Fatal(err)
	}
	link, room := a.link()
	u, err := url.Parse(link)
	if err != nil || room == old.Room || hub.lookup(old.Room) != nil || len(a.offers) != 0 || key == a.pairKey || u.Query().Get("key") != a.pairKey {
		t.Fatal("idle registration did not rotate pairing material")
	}
	fresh := hub.lookup(room).broker
	if code, _ := fresh.offer(sealSDP(key, "offer", nonce, "v=0\r\n"), nil); code != 201 {
		t.Fatal("test setup failed")
	}
	out = httptest.NewRecorder()
	a.handler().ServeHTTP(out, req)
	if out.Code != 403 {
		t.Fatal("old signature survived rotation")
	}
}

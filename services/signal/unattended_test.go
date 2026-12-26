package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

type enrolledHost struct {
	hub                                                 *publicHub
	owner, other, device, deviceToken, credential, pair string
	revision                                            int64
	room                                                registration
}

func (e *enrolledHost) action(t *testing.T, token string, in registryRequest, want int) map[string]any {
	t.Helper()
	out := diagRequest(t, e.hub, "POST", "/v2/action", token, in)
	if out.Code != want {
		t.Fatalf("action %s: status=%d want=%d", in.Action, out.Code, want)
	}
	var result map[string]any
	if want == 200 {
		if err := json.Unmarshal(out.Body.Bytes(), &result); err != nil {
			t.Fatal(err)
		}
	}
	return result
}

func newEnrolledHost(t *testing.T) *enrolledHost {
	t.Helper()
	r, err := loadRegistry(filepath.Join(t.TempDir(), "accounts.json"))
	if err != nil {
		t.Fatal(err)
	}
	e := &enrolledHost{hub: &publicHub{registry: r, rooms: map[string]*publicRoom{}, config: publicConfig{PublicIP: "203.0.113.10", TurnPort: 3478, TurnSecret: secret(), EnrollmentToken: secret()}}, owner: secret(), other: secret(), pair: secret()}
	// Persist a legacy device and two independent bearer sessions before enabling.
	for token, user := range map[string]string{e.owner: "owner", e.other: "other"} {
		r.disk.Logins[tokenHash(token)] = loginRecord{User: user, Expires: time.Now().Add(30 * 24 * time.Hour).Unix()}
	}
	dev := e.action(t, e.owner, registryRequest{Action: "bind", Name: "Lab PC"}, 200)
	e.device = dev["device"].(string)
	e.deviceToken = dev["deviceToken"].(string)
	enable := registryRequest{Action: "host-enable", Device: e.device, DeviceToken: e.deviceToken}
	e.action(t, e.other, enable, 403)
	enabled := e.action(t, e.owner, enable, 200)
	e.credential, _ = enabled["hostCredential"].(string)
	e.revision = int64(enabled["revision"].(float64))
	if e.credential == "" || enabled["enabled"] != true || enabled["device"] != e.device {
		t.Fatal("incomplete enrollment")
	}
	data, err := os.ReadFile(r.path)
	if err != nil || strings.Contains(string(data), e.credential) {
		t.Fatalf("unsafe persisted credential, read error=%v", err)
	}
	return e
}

func (e *enrolledHost) register(t *testing.T, credential string, want int) {
	t.Helper()
	out := diagRequest(t, e.hub, "POST", "/v1/register", credential, map[string]any{"device": e.device, "revision": e.revision, "authVersion": 2, "clientToken": clientCapability(e.pair)})
	if out.Code != want {
		t.Fatalf("registration status=%d want=%d", out.Code, want)
	}
	if want != 201 {
		return
	}
	if err := json.Unmarshal(out.Body.Bytes(), &e.room); err != nil || !validRoomID(e.room.Room) || e.room.HostToken == "" {
		t.Fatalf("invalid registration: %v", err)
	}
}

func (e *enrolledHost) publish(t *testing.T, token string) {
	t.Helper()
	e.publishPIN(t, token, "123456")
}
func (e *enrolledHost) publishPIN(t *testing.T, token, pin string) {
	t.Helper()
	salt := strings.Repeat("0", 64)
	key, err := guestKey(pin, salt)
	if err != nil {
		t.Fatal(err)
	}
	box, err := sealBox(key, e.pair)
	if err != nil {
		t.Fatal(err)
	}
	e.action(t, token, registryRequest{Action: "publish", Device: e.device, Room: e.room.Room, Revision: e.revision, Box: "owner-box", GuestBox: box, Salt: salt, Proof: tokenHash(salt + pin), AuthVersion: 2}, 200)
}

func TestUnattendedExpiredLoginSurvivesRestart(t *testing.T) {
	e := newEnrolledHost(t)
	r := e.hub.registry
	login := r.disk.Logins[tokenHash(e.owner)]
	login.Expires = time.Now().Add(-time.Second).Unix()
	r.disk.Logins[tokenHash(e.owner)] = login
	if err := r.save(); err != nil {
		t.Fatal(err)
	}
	restored, err := loadRegistry(r.path)
	if err != nil {
		t.Fatal(err)
	}
	e.hub.registry = restored
	for _, token := range []string{e.owner, e.credential} {
		e.action(t, token, registryRequest{Action: "owner-connect", Device: e.device}, 401)
	}
	e.register(t, e.owner, 401)
	e.register(t, e.credential, 201)
	e.publish(t, e.credential)
	if out := diagRequest(t, e.hub, "PUT", "/h/v1/lease?room="+e.room.Room, e.room.HostToken, nil); out.Code != 204 {
		t.Fatal("host presence expired with viewer login", out.Code)
	}
}

func TestUnattendedGuestExpiryAndReuse(t *testing.T) {
	e := newEnrolledHost(t)
	e.register(t, e.credential, 201)
	e.publish(t, e.deviceToken)
	r := e.hub.registry
	pin := registryRequest{Action: "resolve", Device: e.device, Code: "123456"}
	presence := r.online[e.device]
	if presence == nil || presence.CodeUntil-time.Now().Unix() < 598 || presence.CodeUntil-time.Now().Unix() > 600 {
		t.Fatal("guest PIN lifetime differs from 10 minutes")
	}
	presence.CodeUntil = time.Now().Unix() - 1
	e.publish(t, e.deviceToken)
	e.action(t, "", pin, 401)
	// Issue a fresh code generation, then retry after a presence renewal.
	pin.Code = "654321"
	e.publishPIN(t, e.deviceToken, pin.Code)
	res := e.action(t, "", pin, 200)
	verifyAdmissionResponse(t, e, res)
	e.publishPIN(t, e.deviceToken, pin.Code)
	e.action(t, "", pin, 401)
}

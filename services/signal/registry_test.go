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

func TestRegistryOwnershipCodesRevocationAndPersistence(t *testing.T) {
	path := filepath.Join(t.TempDir(), "accounts.json")
	r, e := loadRegistry(path)
	if e != nil {
		t.Fatal(e)
	}
	h := &publicHub{registry: r, config: publicConfig{EnrollmentToken: secret()}, rooms: map[string]*publicRoom{}}
	call := func(token string, in registryRequest, want int) map[string]any {
		t.Helper()
		b, _ := json.Marshal(in)
		req := httptest.NewRequest("POST", "/v2/action", strings.NewReader(string(b)))
		req.Header.Set("Authorization", "Bearer "+token)
		out := httptest.NewRecorder()
		h.handler().ServeHTTP(out, req)
		if out.Code != want {
			t.Fatalf("%s: got %d expected %d (%s)", in.Action, out.Code, want, out.Body.String())
		}
		result := map[string]any{}
		json.Unmarshal(out.Body.Bytes(), &result)
		return result
	}
	owner := call("", registryRequest{Action: "register", Username: "owner", Password: strings.Repeat("a", 64), Salt: strings.Repeat("1", 64)}, 200)["token"].(string)
	other := call("", registryRequest{Action: "register", Username: "other", Password: strings.Repeat("b", 64), Salt: strings.Repeat("2", 64)}, 200)["token"].(string)
	dev := call(owner, registryRequest{Action: "bind", Name: "Test PC"}, 200)
	id, deviceToken := dev["device"].(string), dev["deviceToken"].(string)
	call(other, registryRequest{Action: "bind", Name: "Stolen", Device: id, DeviceToken: deviceToken}, 403)
	call(other, registryRequest{Action: "grants", Device: id}, 403)
	room := secret()
	h.rooms[room] = &publicRoom{expires: time.Now().Add(time.Hour)}
	code, salt := "123456", strings.Repeat("0", 64)
	key, _ := guestKey(code, salt)
	box, _ := sealBox(key, "test-pairing")
	publish := registryRequest{Action: "publish", Device: id, Room: room, GuestBox: box, Salt: salt, Proof: tokenHash(salt + code), CodeUntil: time.Now().Add(time.Minute).Unix(), Box: "owner-box"}
	call("wrong", publish, 403)
	call(deviceToken, publish, 200)
	if n := len(call(other, registryRequest{Action: "devices"}, 200)["devices"].([]any)); n != 0 {
		t.Fatal("cross-account device disclosure")
	}
	call("", registryRequest{Action: "resolve", Device: id, Code: "654321"}, 401)
	resolved := call("", registryRequest{Action: "resolve", Device: id, Code: code, Remember: true}, 200)
	plain, e := openBox(key, resolved["box"].(string))
	if e != nil || plain != "test-pairing" {
		t.Fatal("guest vault mismatch", e)
	}
	call("", registryRequest{Action: "resolve", Device: id, Code: code}, 401)
	if !call(deviceToken, publish, 200)["used"].(bool) {
		t.Fatal("used code resurrected by presence")
	}
	grant, auth := resolved["grant"].(string), resolved["grantToken"].(string)
	call("", registryRequest{Action: "grant-connect", Grant: grant, GrantToken: auth}, 409)
	publish.GrantBoxes = map[string]string{grant: "grant-box"}
	call(deviceToken, publish, 200)
	call("", registryRequest{Action: "grant-connect", Grant: grant, GrantToken: "wrong"}, 403)
	call("", registryRequest{Action: "grant-connect", Grant: grant, GrantToken: auth}, 200)
	// Failed persistence must not remove an authorization or terminate a room.
	originalPath := r.path
	r.path = filepath.Join(path, "bad")
	call(owner, registryRequest{Action: "revoke", Device: id, Grant: grant}, 500)
	if r.disk.Grants[grant] == nil || h.lookup(room) == nil {
		t.Fatal("failed transaction changed authorization")
	}
	r.path = originalPath
	call(owner, registryRequest{Action: "revoke", Device: id, Grant: grant}, 200)
	if h.lookup(room) != nil {
		t.Fatal("revocation left room reachable")
	}
	call("", registryRequest{Action: "grant-connect", Grant: grant, GrantToken: auth}, 403)
	call(deviceToken, publish, 409)
	disk, e := loadRegistry(path)
	if e != nil || disk.disk.Devices[id].Revision != 1 || len(disk.disk.Grants) != 0 {
		t.Fatal("revocation was not durable", e)
	}
	content, _ := os.ReadFile(path)
	if strings.Contains(string(content), owner) || strings.Contains(string(content), deviceToken) || strings.Contains(string(content), auth) {
		t.Fatal("raw bearer credential saved")
	}
	call(owner, registryRequest{Action: "logout"}, 200)
	call(owner, registryRequest{Action: "devices"}, 401)
}
func TestRegistryLimitsAndFailedRegistration(t *testing.T) {
	r, _ := loadRegistry("")
	h := &publicHub{registry: r, rooms: map[string]*publicRoom{}}
	r.path = filepath.Join(t.TempDir(), "missing", "store.json")
	b, _ := json.Marshal(registryRequest{Action: "register", Username: "test", Password: strings.Repeat("a", 64), Salt: strings.Repeat("0", 64)})
	out := httptest.NewRecorder()
	h.handler().ServeHTTP(out, httptest.NewRequest("POST", "/v2/action", strings.NewReader(string(b))))
	if out.Code != 500 || len(r.disk.Accounts) != 0 || len(r.disk.Logins) != 0 {
		t.Fatal("failed registration persisted in memory")
	}
	for i := 0; i < 5; i++ {
		if r.limited("device", 5) {
			t.Fatal("early rate limit")
		}
	}
	if !r.limited("device", 5) {
		t.Fatal("rate limit missing")
	}
}

func TestDeleteDeviceOwnershipAndCleanup(t *testing.T) {
	path := filepath.Join(t.TempDir(), "accounts.json")
	r, err := loadRegistry(path)
	if err != nil {
		t.Fatal(err)
	}
	h := &publicHub{registry: r, rooms: map[string]*publicRoom{}}
	call := func(token string, in registryRequest, want int) map[string]any {
		t.Helper()
		b, _ := json.Marshal(in)
		req := httptest.NewRequest("POST", "/v2/action", strings.NewReader(string(b)))
		req.Header.Set("Authorization", "Bearer "+token)
		out := httptest.NewRecorder()
		h.handler().ServeHTTP(out, req)
		if out.Code != want {
			t.Fatalf("%s: got %d want %d (%s)", in.Action, out.Code, want, out.Body.String())
		}
		result := map[string]any{}
		_ = json.Unmarshal(out.Body.Bytes(), &result)
		return result
	}
	register := func(username string) string {
		return call("", registryRequest{Action: "register", Username: username, Password: strings.Repeat("a", 64), Salt: strings.Repeat("1", 64)}, 200)["token"].(string)
	}
	owner, other := register("owner"), register("other")
	device := call(owner, registryRequest{Action: "bind", Name: "Device"}, 200)["device"].(string)
	call(other, registryRequest{Action: "delete-device", Device: device}, 403)
	call(owner, registryRequest{Action: "delete-device", Device: "987654321"}, 404)
	call("", registryRequest{Action: "delete-device", Device: device}, 401)
	room := secret()
	h.rooms[room] = &publicRoom{expires: time.Now().Add(time.Hour)}
	r.online[device] = &devicePresence{Room: room, Until: time.Now().Add(time.Minute).Unix()}
	r.disk.Grants["grant-a"] = &grantRecord{ID: "grant-a", Device: device}
	r.disk.Grants["grant-b"] = &grantRecord{ID: "grant-b", Device: "other-device"}
	r.grantBoxes["grant-a"] = "box-a"
	r.grantBoxes["grant-b"] = "box-b"
	result := call(owner, registryRequest{Action: "delete-device", Device: device}, 200)
	if result["ok"] != true || result["deleted"] != device {
		t.Fatalf("unexpected delete response: %#v", result)
	}
	if r.disk.Devices[device] != nil || r.disk.Grants["grant-a"] != nil || r.grantBoxes["grant-a"] != "" || r.online[device] != nil || h.lookup(room) != nil {
		t.Fatal("device deletion left device, grant, box, presence, or room state")
	}
	if r.disk.Grants["grant-b"] == nil || r.grantBoxes["grant-b"] != "box-b" {
		t.Fatal("deletion removed another device's grant state")
	}
}

func TestRenameDeviceValidationAndOwnership(t *testing.T) {
	r, err := loadRegistry(filepath.Join(t.TempDir(), "accounts.json"))
	if err != nil {
		t.Fatal(err)
	}
	h := &publicHub{registry: r, rooms: map[string]*publicRoom{}}
	call := func(token string, in registryRequest, want int) map[string]any {
		t.Helper()
		b, _ := json.Marshal(in)
		req := httptest.NewRequest("POST", "/v2/action", strings.NewReader(string(b)))
		req.Header.Set("Authorization", "Bearer "+token)
		out := httptest.NewRecorder()
		h.handler().ServeHTTP(out, req)
		if out.Code != want {
			t.Fatalf("%s: got %d want %d (%s)", in.Action, out.Code, want, out.Body.String())
		}
		result := map[string]any{}
		_ = json.Unmarshal(out.Body.Bytes(), &result)
		return result
	}
	owner := call("", registryRequest{Action: "register", Username: "owner", Password: strings.Repeat("a", 64), Salt: strings.Repeat("1", 64)}, 200)["token"].(string)
	other := call("", registryRequest{Action: "register", Username: "other", Password: strings.Repeat("b", 64), Salt: strings.Repeat("2", 64)}, 200)["token"].(string)
	device := call(owner, registryRequest{Action: "bind", Name: "Original"}, 200)["device"].(string)
	call("", registryRequest{Action: "rename-device", Device: device, Name: "New"}, 401)
	call(other, registryRequest{Action: "rename-device", Device: device, Name: "New"}, 403)
	call(owner, registryRequest{Action: "rename-device", Device: device, Name: "  "}, 400)
	call(owner, registryRequest{Action: "rename-device", Device: device, Name: strings.Repeat("x", 81)}, 400)
	result := call(owner, registryRequest{Action: "rename-device", Device: device, Name: "  New Device  "}, 200)
	if result["ok"] != true || result["device"] != device || result["name"] != "New Device" || r.disk.Devices[device].Name != "New Device" {
		t.Fatalf("rename did not trim and persist name: %#v", result)
	}
}

func TestPublishedCodeUsesServerClockAndHeartbeatCannotExtendIt(t *testing.T) {
	r, _ := loadRegistry("")
	device, token, room := "123456789", secret(), secret()
	r.disk.Devices[device] = &deviceRecord{ID: device, Secret: tokenHash(token)}
	h := &publicHub{registry: r, rooms: map[string]*publicRoom{room: {expires: time.Now().Add(time.Hour)}}}
	call := func(in registryRequest, want int) {
		t.Helper()
		b, _ := json.Marshal(in)
		req := httptest.NewRequest("POST", "/v2/action", strings.NewReader(string(b)))
		req.Header.Set("Authorization", "Bearer "+token)
		out := httptest.NewRecorder()
		h.handler().ServeHTTP(out, req)
		if out.Code != want {
			t.Fatalf("%s: got %d, want %d: %s", in.Action, out.Code, want, out.Body.String())
		}
	}
	for _, skew := range []int64{2, 86400, -86400} {
		salt, code := tokenHash(secret()), "123456"
		in := registryRequest{Action: "publish", Device: device, Room: room, Salt: salt, Proof: tokenHash(salt + code), GuestBox: "test-box", CodeUntil: time.Now().Unix() + 600 + skew}
		before := time.Now().Unix()
		call(in, 200)
		expires := r.online[device].CodeUntil
		if expires < before+600 || expires > time.Now().Unix()+600 {
			t.Fatal("code lifetime is not server bounded")
		}
		in.CodeUntil += 86400
		call(in, 200)
		if r.online[device].CodeUntil != expires {
			t.Fatal("heartbeat extended code lifetime")
		}
		r.online[device].CodeUntil = before - 1
		call(in, 200)
		if r.online[device].CodeUntil != before-1 {
			t.Fatal("expired code resurrected")
		}
		call(registryRequest{Action: "resolve", Device: device, Code: code}, 401)
		r.online[device].Used = true
		call(in, 200)
		if !r.online[device].Used {
			t.Fatal("used code resurrected")
		}
	}
}
func TestVaultTamperAndProtectedProfile(t *testing.T) {
	salt := strings.Repeat("00", 32)
	login, vault, e := accountKeys("test-password-123", salt)
	if e != nil || len(login) != 64 {
		t.Fatal(e)
	}
	box, e := sealBox(vault, "rdpplus://test")
	if e != nil {
		t.Fatal(e)
	}
	if out, e := openBox(vault, box); e != nil || out != "rdpplus://test" {
		t.Fatal(e)
	}
	if _, e = openBox(secret(), box); e == nil {
		t.Fatal("wrong vault key accepted")
	}
	if _, e = openBox(vault, box[:len(box)-4]); e == nil {
		t.Fatal("truncated box accepted")
	}
	path := filepath.Join(t.TempDir(), "profile.dat")
	p := clientProfile{Token: secret(), Vault: vault, Name: "test"}
	if e = saveProfile(path, p); e != nil {
		t.Fatal(e)
	}
	q, e := readProfile(path)
	if e != nil || q.Token != p.Token || q.Vault != vault {
		t.Fatal("profile roundtrip", e)
	}
}
func TestDesktopOriginAndToken(t *testing.T) {
	d := &desktopBridge{origin: "http://127.0.0.1:12345", token: secret(), profilePath: filepath.Join(t.TempDir(), "p")}
	for _, test := range []struct {
		host, origin, token string
		want                int
	}{{"evil.test:12345", d.origin, d.token, 403}, {"127.0.0.1:12345", "https://evil.test", d.token, 403}, {"127.0.0.1:12345", d.origin, "wrong", 403}, {"127.0.0.1:12345", d.origin, d.token, 200}} {
		q := httptest.NewRequest("POST", d.origin+"/api", strings.NewReader(`{"action":"status"}`))
		q.Host = test.host
		q.Header.Set("Origin", test.origin)
		q.Header.Set("Authorization", "Bearer "+test.token)
		w := httptest.NewRecorder()
		d.handler().ServeHTTP(w, q)
		if w.Code != test.want {
			t.Fatal(w.Code, test.want)
		}
	}
}

func TestLastSeenPresentation(t *testing.T) {
	device := &deviceRecord{LastSeen: 100}
	if got := lastSeenOf(device, nil); got != 100 {
		t.Fatalf("offline last seen: %d", got)
	}
	if got := lastSeenOf(device, &devicePresence{Until: 200}); got != 170 {
		t.Fatalf("live presence start: %d", got)
	}
	if got := lastSeenOf(&deviceRecord{LastSeen: 300}, &devicePresence{Until: 200}); got != 300 {
		t.Fatalf("stale presence must not move time backwards: %d", got)
	}
}

func TestDesktopDiagnosticsHasNoSecrets(t *testing.T) {
	d := &desktopBridge{dir: t.TempDir(), profilePath: filepath.Join(t.TempDir(), "profile.json"), sessionDir: t.TempDir()}
	out, err := d.diagnostics()
	if err != nil {
		t.Fatal(err)
	}
	text, _ := out["text"].(string)
	if !strings.Contains(text, "RDPPlus 桌面诊断") || !strings.Contains(text, version) {
		t.Fatalf("diagnostics text incomplete: %s", text)
	}
	if strings.Contains(strings.ToLower(text), "token") || strings.Contains(text, "grantKey") {
		t.Fatal("diagnostics leaked credentials")
	}
}

package main

import (
	"encoding/json"
	"net/http/httptest"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
)

func TestHolderRevocationExpiryAndOwnerManagement(t *testing.T) {
	r, err := loadRegistry(filepath.Join(t.TempDir(), "accounts.json"))
	if err != nil {
		t.Fatal(err)
	}
	room, device, auth, other := secret(), "123456789", secret(), secret()
	h := &publicHub{registry: r, rooms: map[string]*publicRoom{room: {expires: time.Now().Add(time.Hour)}}}
	r.disk.Devices[device] = &deviceRecord{ID: device, Owner: "owner", Secret: tokenHash("device-auth")}
	r.disk.Logins[tokenHash("owner-login")] = loginRecord{User: "owner", Expires: time.Now().Add(time.Hour).Unix()}
	r.disk.Grants["one"] = &grantRecord{ID: "one", Device: device, Label: "Tablet", Kind: "android", Secret: tokenHash(auth), Expires: time.Now().Add(time.Hour).Unix()}
	r.disk.Grants["two"] = &grantRecord{ID: "two", Device: device, Secret: tokenHash(other), Expires: time.Now().Add(time.Hour).Unix()}
	r.online[device] = &devicePresence{Room: room, Until: time.Now().Add(time.Hour).Unix()}
	r.grantBoxes["one"] = "box"
	call := func(token string, in registryRequest, want int) map[string]any {
		t.Helper()
		b, _ := json.Marshal(in)
		q := httptest.NewRequest("POST", "/v2/action", strings.NewReader(string(b)))
		q.Header.Set("Authorization", "Bearer "+token)
		w := httptest.NewRecorder()
		h.handler().ServeHTTP(w, q)
		if w.Code != want {
			t.Fatalf("%s got %d want %d: %s", in.Action, w.Code, want, w.Body.String())
		}
		out := map[string]any{}
		json.Unmarshal(w.Body.Bytes(), &out)
		return out
	}
	call("", registryRequest{Action: "grant-revoke", Grant: "one", GrantToken: other}, 403)
	call("owner-login", registryRequest{Action: "grant-revoke", Grant: "one"}, 403)
	call("", registryRequest{Action: "grant-connect", Grant: "one", GrantToken: auth}, 200)
	items := call("owner-login", registryRequest{Action: "grants", Device: device}, 200)["grants"].([]any)
	for _, item := range items {
		g := item.(map[string]any)
		if g["id"] == "one" && (g["kind"] != "android" || g["lastConnected"].(float64) <= 0) {
			t.Fatal("missing grant metadata")
		}
	}
	r.disk.Grants["one"].Expires = time.Now().Unix() - 1
	call("", registryRequest{Action: "grant-connect", Grant: "one", GrantToken: "wrong"}, 403)
	call("", registryRequest{Action: "grant-connect", Grant: "one", GrantToken: auth}, 410)
	path := r.path
	r.path = filepath.Join(path, "bad")
	call("", registryRequest{Action: "grant-revoke", Grant: "one", GrantToken: auth}, 500)
	if r.disk.Grants["one"] == nil || h.lookup(room) == nil {
		t.Fatal("failed persistence changed live authority")
	}
	r.path = path
	call("", registryRequest{Action: "grant-revoke", Grant: "one", GrantToken: auth}, 200)
	if r.disk.Grants["one"] != nil || r.grantBoxes["one"] != "" || h.lookup(room) != nil || r.disk.Devices[device].Revision != 1 {
		t.Fatal("revocation did not invalidate room and grant")
	}
	call("", registryRequest{Action: "grant-connect", Grant: "one", GrantToken: auth}, 403)
	call("", registryRequest{Action: "revoke-all", Device: device}, 403)
	call("owner-login", registryRequest{Action: "revoke-all", Device: device}, 200)
	reloaded, e := loadRegistry(path)
	if e != nil || len(reloaded.disk.Grants) != 0 || reloaded.disk.Devices[device].Revision != 2 {
		t.Fatal("revoke-all not durable", e)
	}
}

func TestConcurrentHolderRevocationsAreSerialized(t *testing.T) {
	r, _ := loadRegistry("")
	r.disk.Devices["d"] = &deviceRecord{ID: "d"}
	r.disk.Grants["g"] = &grantRecord{ID: "g", Device: "d", Secret: tokenHash("credential")}
	h := &publicHub{registry: r, rooms: map[string]*publicRoom{}}
	var wg sync.WaitGroup
	codes := make(chan int, 2)
	for i := 0; i < 2; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			w := httptest.NewRecorder()
			h.handler().ServeHTTP(w, httptest.NewRequest("POST", "/v2/action", strings.NewReader(`{"action":"grant-revoke","grant":"g","grantToken":"credential"}`)))
			codes <- w.Code
		}()
	}
	wg.Wait()
	close(codes)
	count := map[int]int{}
	for code := range codes {
		count[code]++
	}
	if count[200] != 1 || count[403] != 1 || r.disk.Devices["d"].Revision != 1 {
		t.Fatal(count)
	}
}

func TestControllerPresentationOnlyExposesLatestKindAndTime(t *testing.T) {
	out := controllerPresentation("11:22:33.444 CLIENT kind=android\nprivate secret\n12:23:34.555 CLIENT kind=browser\n")
	if out["kind"] != "浏览器" || out["since"] != "12:23:34" || len(out) != 2 {
		t.Fatal(out)
	}
}

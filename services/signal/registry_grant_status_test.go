package main

import (
	"encoding/json"
	"net/http/httptest"
	"strings"
	"testing"
	"time"
)

func TestGrantStatusRequiresHolderAndDoesNotMutateAuthority(t *testing.T) {
	r, err := loadRegistry("")
	if err != nil {
		t.Fatal(err)
	}
	now := time.Now().Unix()
	room := secret()
	h := &publicHub{registry: r, rooms: map[string]*publicRoom{room: {expires: time.Now().Add(time.Hour)}}}
	r.disk.Devices["d"] = &deviceRecord{ID: "d", Name: "PC", Owner: "owner", Revision: 7}
	r.disk.Grants["g"] = &grantRecord{ID: "g", Device: "d", Secret: tokenHash("holder"), Key: "never-return", Expires: now + 60, LastConnected: now - 12}
	r.online["d"] = &devicePresence{Room: room, Until: now + 30, Used: true}
	r.grantBoxes["g"] = "never-return-box"
	query := func(credential string, want int) map[string]any {
		t.Helper()
		body, err := json.Marshal(registryRequest{Action: "grant-status", Grant: "g", GrantToken: credential})
		if err != nil {
			t.Fatal(err)
		}
		w := httptest.NewRecorder()
		h.handler().ServeHTTP(w, httptest.NewRequest("POST", "/v2/action", strings.NewReader(string(body))))
		if w.Code != want {
			t.Fatalf("got %d want %d: %s", w.Code, want, w.Body.String())
		}
		if want != 200 {
			return nil
		}
		var result map[string]any
		if err := json.Unmarshal(w.Body.Bytes(), &result); err != nil {
			t.Fatal(err)
		}
		return result
	}
	query("wrong", 403)
	before, err := json.Marshal(r.disk)
	if err != nil {
		t.Fatal(err)
	}
	result := query("holder", 200)
	if result["online"] != true || result["id"] != "d" || result["expires"] != float64(now+60) || result["lastConnected"] != float64(now-12) {
		t.Fatal(result)
	}
	if len(result) != 5 {
		t.Fatal("unexpected presentation fields", result)
	}
	after, err := json.Marshal(r.disk)
	if err != nil {
		t.Fatal(err)
	}
	if string(before) != string(after) || !r.online["d"].Used || r.grantBoxes["g"] != "never-return-box" {
		t.Fatal("read changed authority")
	}
	r.online["d"].Until = now - 1
	if query("holder", 200)["online"] != false {
		t.Fatal("expired presence reported online")
	}
	r.disk.Grants["g"].Expires = now - 1
	if query("holder", 200)["expires"] != float64(now-1) {
		t.Fatal("expiry hidden")
	}
	r.online["d"].Until = now + 30
	delete(h.rooms, room)
	if query("holder", 200)["online"] != false {
		t.Fatal("missing room reported online")
	}
	delete(r.disk.Devices, "d")
	query("holder", 404)
	delete(r.disk.Grants, "g")
	query("holder", 403)
}

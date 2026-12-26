package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"reflect"
	"testing"
)

// Schema used by the pre-T9 registry. JSON's unknown-field handling is part of
// the persisted format: display metadata is additive, authority fields unchanged.
type legacyGrantRecord struct {
	ID, Device, Label, Secret, Key string
	Expires                        int64
}
type legacyRegistryDisk struct {
	Accounts map[string]accountRecord
	Logins   map[string]loginRecord
	Devices  map[string]*deviceRecord
	Grants   map[string]*legacyGrantRecord
}

func TestStateOldNewOldCompatibility(t *testing.T) {
	old := legacyRegistryDisk{Accounts: map[string]accountRecord{"fixture": {Salt: "salt", Password: []byte{1, 2, 3}}}, Logins: map[string]loginRecord{"login-hash": {User: "fixture", Expires: 4000000000}}, Devices: map[string]*deviceRecord{"123456789": {ID: "123456789", Owner: "fixture", Name: "test", Secret: "device-hash", Revision: 7}}, Grants: map[string]*legacyGrantRecord{"g": {ID: "g", Device: "123456789", Label: "tablet", Secret: "grant-hash", Key: "key", Expires: 4000000000}}}
	b, err := json.Marshal(old)
	if err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(t.TempDir(), "accounts.json")
	if err = os.WriteFile(path, b, 0600); err != nil {
		t.Fatal(err)
	}
	current, err := loadRegistry(path)
	if err != nil {
		t.Fatal(err)
	}
	if current.disk.Grants["g"].Kind != "" || current.disk.Grants["g"].LastConnected != 0 {
		t.Fatal("missing metadata was not optional")
	}
	current.disk.Grants["g"].Kind = "android"
	current.disk.Grants["g"].LastConnected = 1700000000
	if err = current.save(); err != nil {
		t.Fatal(err)
	}
	b, err = os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var rollback legacyRegistryDisk
	if err = json.Unmarshal(b, &rollback); err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(old, rollback) {
		t.Fatal("new serialization changed legacy authority fields")
	}
	b, err = json.Marshal(rollback)
	if err != nil {
		t.Fatal(err)
	}
	if err = os.WriteFile(path, b, 0600); err != nil {
		t.Fatal(err)
	}
	current, err = loadRegistry(path)
	if err != nil || current.disk.Devices["123456789"].Revision != 7 || current.disk.Grants["g"].Secret != "grant-hash" {
		t.Fatal("rollback re-save is not forward-readable", err)
	}
}

// Opt-in release gate. Read the real state without mutating it, write a private
// copy in the release directory, then let the actual old executable load it.
func TestReleaseStateReadWrite(t *testing.T) {
	source, dest := os.Getenv("RDPPLUS_COMPAT_SOURCE"), os.Getenv("RDPPLUS_COMPAT_DEST")
	if source == "" || dest == "" {
		t.Skip("release gate only")
	}
	if filepath.Clean(source) == filepath.Clean(dest) {
		t.Fatal("copy must not replace live state")
	}
	original, err := os.ReadFile(source)
	if err != nil {
		t.Fatal("cannot read source state")
	}
	r, err := loadRegistry(source)
	if err != nil {
		t.Fatal("new reader rejects existing state")
	}
	r.path = dest
	if err = r.save(); err != nil {
		t.Fatal("cannot save compatibility copy")
	}
	after, err := os.ReadFile(source)
	if err != nil || string(original) != string(after) {
		t.Fatal("live state changed during read-only compatibility gate")
	}
	// Authority equality also verifies bytes/password hashes across new serialization.
	var a, b legacyRegistryDisk
	copyBytes, err := os.ReadFile(dest)
	if err != nil {
		t.Fatal(err)
	}
	if json.Unmarshal(original, &a) != nil || json.Unmarshal(copyBytes, &b) != nil || !reflect.DeepEqual(a, b) {
		t.Fatal("legacy authority fields changed")
	}
	t.Logf("existing state read/write compatible: accounts=%d devices=%d grants=%d", len(r.disk.Accounts), len(r.disk.Devices), len(r.disk.Grants))
}

// A literal old record avoids inheriting new fields from the current Go type.
func TestStateLegacyDeviceCannotAcquireUnattendedAuthority(t *testing.T) {
	path := filepath.Join(t.TempDir(), "accounts.json")
	const legacy = `{"Accounts":{},"Logins":{},"Grants":{},"Devices":{"123456789":{"ID":"123456789","Name":"legacy","Owner":"owner","Secret":"old-hash","Revision":7}}}`
	if err := os.WriteFile(path, []byte(legacy), 0600); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 2; i++ {
		r, err := loadRegistry(path)
		if err != nil {
			t.Fatal(err)
		}
		d := r.disk.Devices["123456789"]
		if d == nil || d.Owner != "owner" || d.Secret != "old-hash" || d.Revision != 7 || d.HostEnabled || d.HostCredentialHash != "" {
			t.Fatal("legacy authority or enrollment changed")
		}
		if r.verifyHostCredential(d.ID, "old-hash", 7) {
			t.Fatal("legacy device secret became an unattended credential")
		}
		if err := r.save(); err != nil {
			t.Fatal(err)
		}
	}
}

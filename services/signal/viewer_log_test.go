package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestViewerLogScrubsAndBounds(t *testing.T) {
	dir := t.TempDir()
	now := time.Date(2026, 11, 4, 10, 0, 0, 0, time.UTC)
	lines := []string{"10:00:00.001 ICE path=直连 peer 192.168.1.20 and 2001:db8:1:2::5", "plain\nsecond", strings.Repeat("a", 1000)}
	if e := appendViewerLog(dir, lines, now); e != nil {
		t.Fatal(e)
	}
	b, e := os.ReadFile(filepath.Join(dir, "viewer-logs", "viewer-20261104.log"))
	if e != nil {
		t.Fatal(e)
	}
	text := string(b)
	if strings.Contains(text, "192.168") || strings.Contains(text, "2001:db8") {
		t.Fatalf("address leaked: %q", text)
	}
	if !strings.Contains(text, "10:00:00.000 plain") || !strings.Contains(text, "ICE path=直连") {
		t.Fatalf("unexpected content: %q", text)
	}
	for _, line := range strings.Split(strings.TrimSpace(text), "\n") {
		if len([]rune(line)) > viewerLogLineMax+20 {
			t.Fatalf("line too long: %d", len(line))
		}
	}
	for day := 1; day <= 12; day++ {
		if e := appendViewerLog(dir, []string{"x"}, now.AddDate(0, 0, day)); e != nil {
			t.Fatal(e)
		}
	}
	entries, _ := os.ReadDir(filepath.Join(dir, "viewer-logs"))
	if len(entries) > viewerLogDays {
		t.Fatalf("old logs kept: %d", len(entries))
	}
}

func TestViewerPrefs(t *testing.T) {
	dir := t.TempDir()
	if p := readViewerPrefs(dir); p.Quality != "smooth" || p.Network != "auto" {
		t.Fatalf("defaults: %+v", p)
	}
	if _, e := updateViewerPrefs(dir, "saver", "cellular", "", nil); e != nil {
		t.Fatal(e)
	}
	if p := readViewerPrefs(dir); p.Quality != "saver" || p.Network != "cellular" || p.Rdpt != "auto" {
		t.Fatalf("stored: %+v", p)
	}
	// RDPT switch: off sticks, unknown values are refused, other fields are kept.
	if _, e := updateViewerPrefs(dir, "", "", "off", nil); e != nil {
		t.Fatal(e)
	}
	if p := readViewerPrefs(dir); p.Rdpt != "off" || p.Quality != "saver" {
		t.Fatalf("rdpt stored: %+v", p)
	}
	if _, e := updateViewerPrefs(dir, "", "", "maybe", nil); e == nil {
		t.Fatal("invalid rdpt accepted")
	}
	if _, e := updateViewerPrefs(dir, "bogus", "", "", nil); e == nil {
		t.Fatal("invalid quality accepted")
	}
	// A preference saved by an older client under a retired tier maps onto its replacement.
	for old, current := range map[string]string{"ultra": "fast", "clear120": "clear60", "native": "clear60"} {
		legacyDir := t.TempDir()
		if e := os.WriteFile(filepath.Join(legacyDir, "prefs.json"), []byte(`{"quality":"`+old+`","network":"auto"}`), 0o600); e != nil {
			t.Fatal(e)
		}
		if p := readViewerPrefs(legacyDir); p.Quality != current {
			t.Fatalf("legacy %s mapped to %s", old, p.Quality)
		}
	}
	for _, tier := range qualityCatalog.Tiers {
		if _, e := updateViewerPrefs(dir, tier.Value, "auto", "", nil); e != nil {
			t.Fatal(tier.Value, e)
		}
		if p := readViewerPrefs(dir); p.Quality != tier.Value {
			t.Fatal("catalog tier was not persisted", tier.Value, p)
		}
	}
	// Recent connections are presentation-only, newest first, capped at three,
	// and reject anything that is not a nine-digit device code.
	for _, entry := range []viewerRecent{{Device: "111111111", Name: "one"}, {Device: "222222222", Name: "two"}, {Device: "333333333", Name: "three"}, {Device: "444444444", Name: "four"}, {Device: "not-a-code", Name: "bad"}} {
		if _, e := updateViewerPrefs(dir, "", "", "", &entry); e != nil {
			t.Fatal(e)
		}
	}
	p := readViewerPrefs(dir)
	if len(p.Recent) != 3 || p.Recent[0].Device != "444444444" || p.Recent[1].Device != "333333333" || p.Recent[2].Device != "222222222" {
		t.Fatalf("recent ordering/cap: %+v", p.Recent)
	}
	if p.Recent[0].At == 0 {
		t.Fatal("recent timestamp not assigned")
	}
}

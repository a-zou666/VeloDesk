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
	if _, e := updateViewerPrefs(dir, "saver", "cellular", nil); e != nil {
		t.Fatal(e)
	}
	if p := readViewerPrefs(dir); p.Quality != "saver" || p.Network != "cellular" {
		t.Fatalf("stored: %+v", p)
	}
	if _, e := updateViewerPrefs(dir, "bogus", "", nil); e == nil {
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
		if _, e := updateViewerPrefs(dir, tier.Value, "auto", nil); e != nil {
			t.Fatal(tier.Value, e)
		}
		if p := readViewerPrefs(dir); p.Quality != tier.Value {
			t.Fatal("catalog tier was not persisted", tier.Value, p)
		}
	}
	// Recent connections are presentation-only, newest first, capped at three,
	// and reject anything that is not a nine-digit device code.
	for _, entry := range []viewerRecent{{Device: "111111111", Name: "one"}, {Device: "222222222", Name: "two"}, {Device: "333333333", Name: "three"}, {Device: "444444444", Name: "four"}, {Device: "not-a-code", Name: "bad"}} {
		if _, e := updateViewerPrefs(dir, "", "", &entry); e != nil {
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
func TestDiagnosticEventSelection(t *testing.T) {
	for _, tag := range []string{"RDPT_ACTIVE", "RDPT_STOP", "RDPT_RECOVERED", "RDPT_FALLBACK_BEGIN", "RDPT_FALLBACK_READY", "RDPT_FALLBACK_FRAME", "RDPT_GIVE_UP", "ANOMALY_WEAK_NET"} {
		if !diagnosticEvent("3456ms " + tag + " path=relay4") {
			t.Errorf("missing event %s", tag)
		}
	}
	for _, line := range []string{"3456ms RDPT_SAMPLE path=relay4", "3456ms RDPT_OFFER", "3456ms OTHER reason=RDPT_STOP", "3456ms RDPT_PATH_CHANGE path=relay4", "3456ms RDPT_RETRY", "3456ms RDPT_FALLBACK_PRIMARY"} {
		if diagnosticEvent(line) {
			t.Errorf("unexpected event %q", line)
		}
	}
}

func TestDiagnosticLogRotatesAtFileLimit(t *testing.T) {
	dir := t.TempDir()
	now := time.Date(2026, 11, 4, 10, 0, 0, 0, time.UTC)
	path := filepath.Join(dir, "diag-logs", "diag-20261104.log")
	if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
		t.Fatal(err)
	}
	old := strings.Repeat("x", diagLogFileMax)
	if err := os.WriteFile(path, []byte(old), 0644); err != nil {
		t.Fatal(err)
	}
	if err := appendDiagLog(dir, "desktop", "device", []string{"RDPT_RECOVERED path=relay4"}, now); err != nil {
		t.Fatal(err)
	}
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if len(data) > diagLogFileMax || !strings.Contains(string(data), "RDPT_RECOVERED") || strings.Contains(string(data), "xxx") {
		t.Fatalf("daily diagnostics were not bounded and rotated: bytes=%d", len(data))
	}
}

func TestDiagnosticLogPrunesOldestBeforeTotalLimit(t *testing.T) {
	dir := t.TempDir()
	now := time.Date(2026, 11, 8, 10, 0, 0, 0, time.UTC)
	logDir := filepath.Join(dir, "diag-logs")
	if err := os.MkdirAll(logDir, 0755); err != nil {
		t.Fatal(err)
	}
	oldest := filepath.Join(logDir, "diag-20261030.log")
	if err := os.WriteFile(oldest, []byte(strings.Repeat("x", diagLogTotalMax)), 0644); err != nil {
		t.Fatal(err)
	}
	if err := appendDiagLog(dir, "desktop", "device", []string{"RDPT_STOP path=relay4"}, now); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(oldest); !os.IsNotExist(err) {
		t.Fatalf("oldest log should be pruned, stat err=%v", err)
	}
	got, err := readDiagLogTail(dir, 10, now)
	if err != nil || !strings.Contains(got, "RDPT_STOP") {
		t.Fatalf("new diagnostics unavailable after quota prune: %q %v", got, err)
	}
}

func assertNoSampleRows(t *testing.T, dir string) {
	t.Helper()
	logs, err := filepath.Glob(filepath.Join(dir, "diag-logs", "*.log"))
	if err != nil {
		t.Fatal(err)
	}
	for _, name := range logs {
		data, err := os.ReadFile(name)
		if err != nil {
			t.Fatal(err)
		}
		if strings.Contains(string(data), "RDPT_SAMPLE") {
			t.Errorf("%s persisted routine samples (%d bytes)", filepath.Base(name), len(data))
		}
	}
}
func TestViewerRoutineSamplesExcludedFromMixedBatches(t *testing.T) {
	t.Setenv("RDPPLUS_DIAG_SAMPLES", "")
	dir := t.TempDir()
	now := time.Now().UTC()
	if err := appendDiagLog(dir, "windows", "device", []string{"RDPT_SAMPLE fps=60", "RDPT_STOP reason=decode_failed", "RDPT_SAMPLE fps=59"}, now); err != nil {
		t.Fatal(err)
	}
	assertNoSampleRows(t, dir)
	data, err := os.ReadFile(filepath.Join(dir, "diag-logs", "diag-"+now.Format("20060102")+".log"))
	if err != nil || strings.Count(string(data), "RDPT_STOP") != 1 {
		t.Fatalf("lost actionable diagnostic: %v", err)
	}
}

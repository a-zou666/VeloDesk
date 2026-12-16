package main

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestHostDiagnosticsCursorSpoolAndTruncation(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "rdpplus-host.exe.log")
	spool := filepath.Join(dir, "host-telemetry.json")
	now := time.Date(2026, 12, 16, 0, 0, 1, 0, time.FixedZone("CST", 8*3600))
	state, err := loadHostDiagnosticState(spool)
	if err != nil {
		t.Fatal(err)
	}
	content := "23:59:59.000 RDPT tx_kbps=8000 rtt_ms=45 loss=2% path=relay4\n00:00:00.100 CLIPBOARD_SENT text=private\n00:00:00.200 RDPT_STREAM start path=relay4\npartial"
	if err = os.WriteFile(path, []byte(content), 0600); err != nil {
		t.Fatal(err)
	}
	changed, urgent, err := state.read(path, now)
	if err != nil || !changed || !urgent || len(state.Events) != 2 {
		t.Fatalf("read: changed=%v urgent=%v events=%v err=%v", changed, urgent, state.Events, err)
	}
	if state.Events[0].At != "2026-12-15T15:59:59Z" {
		t.Fatalf("midnight time: %s", state.Events[0].At)
	}
	if err = state.save(spool); err != nil {
		t.Fatal(err)
	}
	loaded, err := loadHostDiagnosticState(spool)
	if err != nil || loaded.Offset != state.Offset || loaded.Session != state.Session || len(loaded.Events) != 2 {
		t.Fatalf("resume failed: %+v %v", loaded, err)
	}
	if changed, _, err = loaded.read(path, now); err != nil || changed || len(loaded.Events) != 2 {
		t.Fatalf("duplicate tail: %v %v", changed, err)
	}
	if err = os.WriteFile(path, []byte("00:00:01.000 RATE target_kbps=4000 rtt_ms=60\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if _, urgent, err = loaded.read(path, now); err != nil || !urgent || len(loaded.Events) != 4 || loaded.Events[2].Line != "ANOMALY_HOST_LOG_TRUNCATED" {
		t.Fatalf("truncate not recorded: %+v %v", loaded, err)
	}
}

func TestHostDiagnosticsExcludeContentAndBoundQueue(t *testing.T) {
	now := time.Now()
	for _, event := range []string{"RDPT_ACTIVE path=relay4", "RDPT_STARTUP_COMPATIBILITY video=ready", "ANOMALY_ENCODER_FALLBACK reason=hardware_failed", "ANOMALY_LOW_RATE target_bps=500000", "ANOMALY_CONGESTION_FLUSH debt_ms=400", "ANOMALY_CLARITY_REFRESH"} {
		if line, _, ok := hostDiagnosticLine(event, now); !ok || line != event {
			t.Fatalf("real host transition excluded: %s", event)
		}
	}
	for _, line := range []string{"TEXT hello", "CLIPBOARD_SECRET secret", "a=candidate:1 udp 203.0.113.7", "INPUT key=42", "AUTH token=secret"} {
		if _, _, ok := hostDiagnosticLine(line, now); ok {
			t.Fatalf("private content admitted: %s", line)
		}
	}
	if line, _, ok := hostDiagnosticLine("RATE target_kbps=4000 remote=203.0.113.7", now); !ok || strings.Contains(line, "203.0.113.7") {
		t.Fatalf("address escaped: %s", line)
	}
	var state hostDiagnosticState
	for i := 0; i < hostDiagnosticQueueLimit+3; i++ {
		state.add("RDPT rtt_ms=42", now)
	}
	if len(state.Events) > hostDiagnosticQueueLimit || !strings.Contains(state.Events[len(state.Events)-1].Line, "ANOMALY_DIAG_OVERFLOW") {
		t.Fatal("overflow was not bounded and visible")
	}
	for i := 1; i < len(state.Events); i++ {
		if state.Events[i].Seq <= state.Events[i-1].Seq {
			t.Fatal("queue lost ordering")
		}
	}
}

func TestHostDiagnosticsRedactsBearerAuthorization(t *testing.T) {
	line, _, ok := hostDiagnosticLine("RDPT Authorization: Bearer abc123", time.Now())
	if !ok || strings.Contains(line, "abc123") || !strings.Contains(line, "[REDACTED]") {
		t.Fatalf("bearer credential escaped: %q", line)
	}
}

func TestHostDiagnosticsSkipsOversizedLineAndContinues(t *testing.T) {
	path := filepath.Join(t.TempDir(), "rdpplus-host.exe.log")
	data := strings.Repeat("x", 256<<10+1) + "\n00:00:01.000 RATE target_kbps=4000\n"
	if err := os.WriteFile(path, []byte(data), 0600); err != nil {
		t.Fatal(err)
	}
	var state hostDiagnosticState
	changed, _, err := state.read(path, time.Now())
	if err != nil || !changed || state.Offset != int64(len(data)) || len(state.Events) != 1 || !strings.HasPrefix(state.Events[0].Line, "RATE ") {
		t.Fatalf("oversized line blocked later record: changed=%v offset=%d events=%+v err=%v", changed, state.Offset, state.Events, err)
	}
}

func TestHostDiagnosticsRequireAcknowledgedUpload(t *testing.T) {
	var requests [][]byte
	status := http.StatusServiceUnavailable
	ack := uint64(0)
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path != "/v1/diag-log" || r.Header.Get("Authorization") != "Bearer host-capability" || r.Header.Get("Content-Type") != "application/json" {
			t.Error("wrong diagnostic authentication")
		}
		var body json.RawMessage
		if err := json.NewDecoder(r.Body).Decode(&body); err != nil {
			t.Error(err)
		}
		requests = append(requests, body)
		w.WriteHeader(status)
		json.NewEncoder(w).Encode(map[string]uint64{"acceptedThrough": ack})
	}))
	defer server.Close()
	agent := &publicAgent{remote: &pinnedRemote{config: enrollmentConfig{Server: server.URL}, client: server.Client()}, registration: registration{HostToken: "host-capability"}}
	state := hostDiagnosticState{Session: "b36ef843-0022-42cf-92bf-19744f3bfa63"}
	state.add("RDPT rtt_ms=42", time.Now())
	if err := agent.uploadHostDiagnostics(&state, "device", "Windows/x64"); err == nil || len(state.Events) != 1 {
		t.Fatal("failed upload removed pending event")
	}
	status = http.StatusOK
	if err := agent.uploadHostDiagnostics(&state, "device", "Windows/x64"); err == nil || len(state.Events) != 1 {
		t.Fatal("incomplete acknowledgement removed pending event")
	}
	ack = 1
	if err := agent.uploadHostDiagnostics(&state, "device", "Windows/x64"); err != nil || len(state.Events) != 0 {
		t.Fatalf("acknowledged upload failed: %v", err)
	}
	if len(requests) != 3 || string(requests[0]) != string(requests[1]) || string(requests[1]) != string(requests[2]) {
		t.Fatal("retry changed event identity or body")
	}
}

func TestHostDiagnosticsRecoverInterruptedTailAndSkipCorruptBacklog(t *testing.T) {
	root := t.TempDir()
	oldDir := filepath.Join(root, "session-old")
	badDir := filepath.Join(root, "session-corrupt")
	for _, directory := range []string{oldDir, badDir} {
		if err := os.MkdirAll(directory, 0700); err != nil {
			t.Fatal(err)
		}
	}
	path := filepath.Join(oldDir, "host-telemetry.json")
	state, err := loadHostDiagnosticState(path)
	if err != nil {
		t.Fatal(err)
	}
	state.Server = "server-id"
	if err = state.save(path); err != nil {
		t.Fatal(err)
	}
	if err = os.WriteFile(filepath.Join(oldDir, "rdpplus-host.exe.log"), []byte("12:00:01.000 RDPT rtt_ms=97 loss=4%\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if err = os.WriteFile(filepath.Join(badDir, "host-telemetry.json"), []byte("corrupt"), 0600); err != nil {
		t.Fatal(err)
	}
	paths, err := hostDiagnosticBacklog(root, filepath.Join(root, "session-current"), "server-id")
	if err != nil || len(paths) != 1 || paths[0] != path {
		t.Fatalf("healthy interrupted session was blocked: %v %v", paths, err)
	}
	loaded, err := loadHostDiagnosticState(path)
	if err != nil || len(loaded.Events) != 1 || !strings.Contains(loaded.Events[0].Line, "rtt_ms=97") {
		t.Fatalf("final log sample was lost: %+v %v", loaded, err)
	}
	if _, err = hostDiagnosticBacklog(root, "", "server-id"); err != nil {
		t.Fatal(err)
	}
	loaded, err = loadHostDiagnosticState(path)
	if err != nil || len(loaded.Events) != 1 {
		t.Fatalf("tail recovery duplicated events: %+v %v", loaded, err)
	}
}

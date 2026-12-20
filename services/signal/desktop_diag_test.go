package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
)

func diagnosticTestEvents() []desktopDiagnosticEvent {
	return []desktopDiagnosticEvent{{Seq: 7, At: "2026-12-16T15:00:00Z", Line: "VIEWER_MEDIA_SAMPLE rtt_ms=23.0 fps=59.9 mbps=6.0 jitter_ms=1.0 lost=0 packets=400 path=relay"}, {Seq: 8, At: "2026-12-16T15:00:01Z", Line: "VIEWER_FAILED state=3 reason=connection_failed"}}
}

func TestDiagnosticDeviceIdentityIsStableAcrossProcesses(t *testing.T) {
	directory := t.TempDir()
	var wait sync.WaitGroup
	results := make(chan string, 16)
	for i := 0; i < 16; i++ {
		wait.Add(1)
		go func() {
			defer wait.Done()
			id, err := diagnosticDeviceID(directory)
			if err != nil {
				t.Error(err)
				return
			}
			results <- id
		}()
	}
	wait.Wait()
	close(results)
	identity := ""
	for id := range results {
		if identity == "" {
			identity = id
		}
		if id != identity || !diagnosticUUIDPattern.MatchString(id) {
			t.Fatalf("unstable diagnostic ID %q", id)
		}
	}
}

func TestDesktopDiagnosticValidationRejectsSensitiveFields(t *testing.T) {
	events := diagnosticTestEvents()
	if err := validateDesktopDiagnosticEvents(events); err != nil {
		t.Fatal(err)
	}
	for _, line := range []string{"VIEWER_FAILED error=hello", "VIEWER_STATE room=secret", "VIEWER_STATE key=secret", "VIEWER_STATE sdp=secret", "VIEWER_STATE ip=127.0.0.1", "VIEWER_STATE text=typed", "VIEWER_STATE clipboard=value", "VIEWER_SAMPLE path=192.0.2.1", "VIEWER_FAILED reason=127.0.0.1", "VIEWER_FAILED reason=leak\nVIEWER_STATE state=2"} {
		copy := append([]desktopDiagnosticEvent(nil), events...)
		copy[0].Line = line
		if validateDesktopDiagnosticEvents(copy) == nil {
			t.Fatalf("accepted unsafe line %q", line)
		}
	}
}

func TestDesktopDiagnosticPoisonEventIsSkipped(t *testing.T) {
	events := diagnosticTestEvents()
	events[0].Line = "VIEWER_FAILED error=secret"
	filtered := filterDesktopDiagnosticEvents(events)
	if len(filtered) != 1 || filtered[0].Seq != 8 {
		t.Fatalf("poison row was not isolated: %+v", filtered)
	}
}

func TestUploadDiagnosticsReturnsExplicitResultWithoutCredentials(t *testing.T) {
	d := &desktopBridge{profilePath: filepath.Join(t.TempDir(), "profile.dat")}
	out, err := d.action(desktopRequest{Action: "upload-diagnostics"})
	if err != nil {
		t.Fatal(err)
	}
	result, ok := out.(map[string]any)
	if !ok || result["ok"] != false || result["uploaded"] != 0 || result["error"] == "" {
		t.Fatalf("unclear upload result: %#v", out)
	}
}

func TestDesktopDiagnosticSpoolRetriesAndRecoversAfterExit(t *testing.T) {
	directory := t.TempDir()
	u, err := newDesktopDiagnosticUploads(directory)
	if err != nil {
		t.Fatal(err)
	}
	scope := strings.Repeat("a", 64)
	session := "4b967fe0-157b-43cd-9cd8-fbd87ca161ee"
	events := diagnosticTestEvents()
	for i := 0; i < 2; i++ {
		through, err := u.enqueue(scope, session, events)
		if err != nil || through != 8 {
			t.Fatalf("enqueue %d %v", through, err)
		}
	}
	if len(u.sessions[0].Events) != 2 {
		t.Fatal("retry duplicated locally queued events")
	}
	now := time.Now()
	calls := 0
	request := func(method, path, body string) (int, string, error) {
		calls++
		var in struct {
			Session string                   `json:"session"`
			Events  []desktopDiagnosticEvent `json:"events"`
		}
		if err := json.Unmarshal([]byte(body), &in); err != nil {
			t.Fatal(err)
		}
		if in.Session != session || len(in.Events) != 2 || in.Events[0].Seq != 7 {
			t.Fatalf("changed retry payload %s", body)
		}
		if strings.Contains(body, "room") || strings.Contains(body, "key") {
			t.Fatal("credential in spool upload")
		}
		return 200, `{"acceptedThrough":7}`, nil
	}
	contexts := map[string]desktopDiagnosticRequest{scope: request}
	if err = u.flush(contexts, now); err == nil {
		t.Fatal("accepted incomplete remote acknowledgement")
	}
	if len(u.sessions[0].Events) != 2 {
		t.Fatal("failed upload lost events")
	}
	if err = u.flush(contexts, now.Add(500*time.Millisecond)); err != nil || calls != 1 {
		t.Fatal("backoff was ignored")
	}
	restored, err := newDesktopDiagnosticUploads(directory)
	if err != nil {
		t.Fatal(err)
	}
	if len(restored.sessions) != 1 || len(restored.sessions[0].Events) != 2 || restored.sessions[0].Session != session {
		t.Fatal("pending diagnostics lost across restart")
	}
	if err = restored.flush(map[string]desktopDiagnosticRequest{}, now); err != nil {
		t.Fatal(err)
	}
	if len(restored.sessions[0].Events) != 2 {
		t.Fatal("missing authentication discarded diagnostics")
	}
	contexts[scope] = func(method, path, body string) (int, string, error) { return 200, `{"acceptedThrough":8}`, nil }
	if err = restored.flush(contexts, now.Add(2*time.Second)); err != nil {
		t.Fatal(err)
	}
	if len(restored.sessions[0].Events) != 0 {
		t.Fatal("acknowledged events retained")
	}
	again, err := newDesktopDiagnosticUploads(directory)
	if err != nil || len(again.sessions[0].Events) != 0 {
		t.Fatal("remote ACK was not saved")
	}
}

func TestDesktopDiagnosticBridgeQueuesWithoutRemoteNetwork(t *testing.T) {
	directory := t.TempDir()
	session := "4b967fe0-157b-43cd-9cd8-fbd87ca161ee"
	pair := &viewerPair{remote: &pinnedRemote{config: enrollmentConfig{Server: "https://unreachable.invalid", Pin: strings.Repeat("0", 64)}}, key: secret(), room: secret(), diagnosticSession: session}
	d := &desktopBridge{profilePath: filepath.Join(directory, "profile.dat"), viewers: map[string]*viewerPair{"handle": pair}}
	if _, err := d.uploadViewerDiagnostics(desktopRequest{Handle: "handle", DiagnosticSession: "5b967fe0-157b-43cd-9cd8-fbd87ca161ee", Events: diagnosticTestEvents()}); err == nil {
		t.Fatal("accepted diagnostics for a different live session")
	}
	if len(d.diagnosticUploads.sessions) != 0 {
		t.Fatal("mismatched session changed the durable queue")
	}
	result, err := d.uploadViewerDiagnostics(desktopRequest{Handle: "handle", DiagnosticSession: session, Events: diagnosticTestEvents()})
	if err != nil {
		t.Fatal(err)
	}
	if result.(map[string]any)["queuedThrough"] != uint64(8) {
		t.Fatal("bridge did not confirm durable sequence")
	}
	data, err := os.ReadFile(filepath.Join(directory, "viewer-telemetry.json"))
	if err != nil {
		t.Fatal(err)
	}
	for _, forbidden := range []string{pair.key, pair.room, "unreachable.invalid"} {
		if strings.Contains(string(data), forbidden) {
			t.Fatal("diagnostic spool persisted connection secrets")
		}
	}
}

func TestDesktopDiagnosticImportsCrashedNativeUIBeforeOpeningNewViewer(t *testing.T) {
	directory := t.TempDir()
	pending := filepath.Join(directory, "diagnostic-pending")
	if err := os.Mkdir(pending, 0700); err != nil {
		t.Fatal(err)
	}
	scope := strings.Repeat("a", 64)
	session := "4b967fe0-157b-43cd-9cd8-fbd87ca161ee"
	path := filepath.Join(pending, scope+"-"+session+".json")
	data, err := json.Marshal(map[string]any{"scope": scope, "session": session, "next": 8, "events": diagnosticTestEvents()})
	if err != nil {
		t.Fatal(err)
	}
	if err = os.WriteFile(path, data, 0600); err != nil {
		t.Fatal(err)
	}
	u, err := newDesktopDiagnosticUploads(directory)
	if err != nil {
		t.Fatal(err)
	}
	if err = u.importPending(map[string]bool{session: true}); err != nil {
		t.Fatal(err)
	}
	if len(u.sessions) != 0 {
		t.Fatal("imported while native viewer could still be writing")
	}
	if err = u.importPending(map[string]bool{}); err != nil {
		t.Fatal(err)
	}
	if len(u.sessions) != 1 || len(u.sessions[0].Events) != 2 || u.sessions[0].Session != session {
		t.Fatal("crashed UI diagnostics not durably imported")
	}
	if _, err = os.Stat(path); !os.IsNotExist(err) {
		t.Fatal("imported pending file retained")
	}
	reloaded, err := newDesktopDiagnosticUploads(directory)
	if err != nil || len(reloaded.sessions[0].Events) != 2 {
		t.Fatal("import was not durable")
	}
}

func TestDesktopDiagnosticCorruptHistoryDoesNotBlockOtherPendingSessions(t *testing.T) {
	directory := t.TempDir()
	pending := filepath.Join(directory, "diagnostic-pending")
	if err := os.Mkdir(pending, 0700); err != nil {
		t.Fatal(err)
	}
	scope := strings.Repeat("a", 64)
	corruptSession := "4b967fe0-157b-43cd-9cd8-fbd87ca161ee"
	validSession := "5b967fe0-157b-43cd-9cd8-fbd87ca161ee"
	corrupt := filepath.Join(pending, scope+"-"+corruptSession+".json")
	valid := filepath.Join(pending, scope+"-"+validSession+".json")
	if err := os.WriteFile(corrupt, []byte("broken metadata"), 0600); err != nil {
		t.Fatal(err)
	}
	data, err := json.Marshal(map[string]any{"scope": scope, "session": validSession, "next": 8, "events": diagnosticTestEvents()})
	if err != nil {
		t.Fatal(err)
	}
	if err = os.WriteFile(valid, data, 0600); err != nil {
		t.Fatal(err)
	}
	u, err := newDesktopDiagnosticUploads(directory)
	if err != nil {
		t.Fatal(err)
	}
	if err = u.importPending(map[string]bool{}); err == nil {
		t.Fatal("corrupt historical spool was not reported")
	}
	if len(u.sessions) != 1 || u.sessions[0].Session != validSession || len(u.sessions[0].Events) != 2 {
		t.Fatal("corrupt history prevented valid session recovery")
	}
	if _, err = os.Stat(valid); !os.IsNotExist(err) {
		t.Fatal("durably imported valid spool remains")
	}
	if _, err = os.Stat(corrupt); err != nil {
		t.Fatal("corrupt evidence was removed")
	}
}

func TestDesktopDiagnosticCorruptTelemetryIsQuarantined(t *testing.T) {
	directory := t.TempDir()
	path := filepath.Join(directory, "viewer-telemetry.json")
	if err := os.WriteFile(path, []byte("{corrupt"), 0600); err != nil {
		t.Fatal(err)
	}
	u, err := newDesktopDiagnosticUploads(directory)
	if err != nil {
		t.Fatalf("corrupt viewer-telemetry.json should be quarantined, got err: %v", err)
	}
	if len(u.sessions) != 0 {
		t.Fatalf("expected empty sessions after quarantine, got %d", len(u.sessions))
	}
	if _, err = os.Stat(path); !os.IsNotExist(err) {
		t.Fatal("original corrupt viewer-telemetry.json still exists")
	}
	matches, _ := filepath.Glob(filepath.Join(directory, "viewer-telemetry.json*.corrupt"))
	if len(matches) != 1 {
		t.Fatalf("expected quarantined .corrupt file, got %v", matches)
	}
}

func TestDesktopDiagnosticRetriesTransient503(t *testing.T) {
	attempts := 0
	req := func(method, path, body string) (int, string, error) {
		attempts++
		if attempts == 1 {
			return 503, "busy", nil
		}
		return 200, `{"acceptedThrough":8}`, nil
	}
	code, resp, err := diagRequestWithRetry(req, "POST", "/v1/diag-log", "{}")
	if err != nil || code != 200 || attempts != 2 || !strings.Contains(resp, "acceptedThrough") {
		t.Fatalf("unexpected retry result: code=%d attempts=%d resp=%q err=%v", code, attempts, resp, err)
	}
}

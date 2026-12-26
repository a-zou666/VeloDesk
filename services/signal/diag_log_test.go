package main

import (
	"bytes"
	"compress/gzip"
	"encoding/json"
	"fmt"
	"log"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
)

func diagRequest(t *testing.T, hub *publicHub, method, path, token string, body any) *httptest.ResponseRecorder {
	t.Helper()
	var data []byte
	if raw, ok := body.(string); ok {
		data = []byte(raw)
	} else if body != nil {
		var err error
		data, err = json.Marshal(body)
		if err != nil {
			t.Fatal(err)
		}
	}
	req := httptest.NewRequest(method, path, bytes.NewReader(data))
	if token != "" {
		req.Header.Set("Authorization", "Bearer "+token)
	}
	out := httptest.NewRecorder()
	hub.handler().ServeHTTP(out, req)
	return out
}
func diagBody(device, session, source string, seqs ...uint64) map[string]any {
	events := make([]diagEvent, 0, len(seqs))
	for _, seq := range seqs {
		events = append(events, diagEvent{Seq: seq, At: "2026-12-16T07:20:30.123-05:00", Line: fmt.Sprintf("RDPT_ACTIVE event-%d", seq)})
	}
	return map[string]any{"source": source, "device": device, "device_name": "测试电脑 One", "session": session, "events": events}
}
func diagAck(t *testing.T, out *httptest.ResponseRecorder) uint64 {
	t.Helper()
	if out.Code != http.StatusOK {
		t.Fatalf("upload status=%d body=%s", out.Code, out.Body.String())
	}
	var ack struct {
		Through uint64 `json:"acceptedThrough"`
	}
	if err := json.Unmarshal(out.Body.Bytes(), &ack); err != nil {
		t.Fatal(err)
	}
	if out.Header().Get("Content-Type") != "application/json" {
		t.Fatal(out.Header())
	}
	return ack.Through
}

func TestDiagEventsAuthentication(t *testing.T) {
	enroll, login, host, viewer := secret(), secret(), secret(), secret()
	hub := &publicHub{stateDir: t.TempDir(), config: publicConfig{EnrollmentToken: enroll}, rooms: map[string]*publicRoom{"room": {hostToken: host, broker: &broker{token: viewer}, expires: time.Now().Add(time.Hour)}}, registry: &registry{disk: registryDisk{Logins: map[string]loginRecord{tokenHash(login): {User: "owner", Expires: time.Now().Add(time.Hour).Unix()}}}}}
	for _, token := range []string{"", secret()} {
		for _, method := range []string{http.MethodPost, http.MethodGet} {
			if out := diagRequest(t, hub, method, "/v1/diag-log", token, diagBody("device", "session", "windows", 1)); out.Code != http.StatusUnauthorized {
				t.Fatalf("%s accepted invalid token, code=%d", method, out.Code)
			}
		}
	}
	for _, credential := range []struct {
		name, token string
		canRead     bool
	}{{"admin", enroll, true}, {"login", login, false}, {"host", host, false}, {"viewer", viewer, false}} {
		t.Run(credential.name, func(t *testing.T) {
			device := "device-" + credential.name
			if ack := diagAck(t, diagRequest(t, hub, http.MethodPost, "/v1/diag-log", credential.token, diagBody(device, "session", "windows", 1))); ack != 1 {
				t.Fatal(ack)
			}
			for _, suffix := range []string{"", "?device=" + device + "&session=session&source=windows"} {
				out := diagRequest(t, hub, http.MethodGet, "/v1/diag-log"+suffix, credential.token, nil)
				if !credential.canRead {
					if out.Code != http.StatusUnauthorized || out.Body.String() != "Unauthorized\n" {
						t.Fatalf("uploader read leaked data: status=%d body=%s", out.Code, out.Body.String())
					}
				} else if out.Code != http.StatusOK || !strings.Contains(out.Body.String(), `device="`+device+`"`) {
					t.Fatalf("administrator read failed: status=%d body=%s", out.Code, out.Body.String())
				}
			}
			if out := diagRequest(t, hub, http.MethodGet, "/v1/diag-log?token="+credential.token, "", nil); out.Code != http.StatusUnauthorized {
				t.Fatal("query token gained read access")
			}
		})
	}
	for _, token := range []string{host, viewer} {
		if out := diagRequest(t, hub, http.MethodPost, "/v1/diag-log?token="+token, "", diagBody("device-query", "session", "windows", 2)); diagAck(t, out) != 2 {
			t.Fatal(out.Body.String())
		}
	}
	req := httptest.NewRequest(http.MethodGet, "/v1/diag-log", nil)
	req.Header.Set("Authorization", login)
	unauthorized := httptest.NewRecorder()
	hub.handler().ServeHTTP(unauthorized, req)
	if unauthorized.Code != http.StatusUnauthorized {
		t.Fatal("untyped authorization header accepted")
	}
	hub.rooms["room"].expires = time.Now().Add(-time.Second)
	if out := diagRequest(t, hub, http.MethodPost, "/v1/diag-log", viewer, diagBody("device", "session", "windows", 3)); out.Code != http.StatusUnauthorized {
		t.Fatal("expired room accepted")
	}
	empty := &publicHub{stateDir: t.TempDir()}
	if out := diagRequest(t, empty, http.MethodGet, "/v1/diag-log", "", nil); out.Code != http.StatusUnauthorized {
		t.Fatal("empty enrollment credential authorized")
	}
	req = httptest.NewRequest(http.MethodGet, "/v1/diag-log", nil)
	req.Header.Set("Authorization", "Bearer ")
	unauthorized = httptest.NewRecorder()
	empty.handler().ServeHTTP(unauthorized, req)
	if unauthorized.Code != http.StatusUnauthorized {
		t.Fatal("empty bearer credential authorized")
	}
}

func TestDiagReadHasNoLegacyOrHostAlias(t *testing.T) {
	enroll, login, host, viewer := secret(), secret(), secret(), secret()
	hub := &publicHub{stateDir: t.TempDir(), config: publicConfig{EnrollmentToken: enroll}, rooms: map[string]*publicRoom{"room": {hostToken: host, broker: &broker{token: viewer}, expires: time.Now().Add(time.Hour)}}, registry: &registry{disk: registryDisk{Logins: map[string]loginRecord{tokenHash(login): {User: "owner", Expires: time.Now().Add(time.Hour).Unix()}}}}}
	diagAck(t, diagRequest(t, hub, http.MethodPost, "/v1/diag-log", enroll, diagBody("private-device", "private-session", "windows", 1)))
	for _, path := range []string{"/v1/viewer-log", "/v1/viewer-log?room=room", "/h/v1/viewer-log?room=room", "/h/v1/diag-log?room=room", "/v2/diag-log"} {
		for _, token := range []string{"", enroll, login, host, viewer} {
			out := diagRequest(t, hub, http.MethodGet, path, token, nil)
			if out.Code != http.StatusUnauthorized && out.Code != http.StatusNotFound {
				t.Fatalf("unexpected alias status for %s: status=%d body=%s", path, out.Code, out.Body.String())
			}
			if strings.Contains(out.Body.String(), "private-device") || strings.Contains(out.Body.String(), "private-session") || strings.Contains(out.Body.String(), "RDPT_ACTIVE") {
				t.Fatalf("alias leaked logs for %s: %s", path, out.Body.String())
			}
		}
	}
}

func TestDiagEventsDedupAndFilters(t *testing.T) {
	t.Setenv("RDPPLUS_DIAG_JOURNAL", "1") // explicitly exercise opt-in deduplication
	token := secret()
	dir := t.TempDir()
	hub := &publicHub{stateDir: dir, config: publicConfig{EnrollmentToken: token}}
	var journal bytes.Buffer
	previous := log.Writer()
	log.SetOutput(&journal)
	defer log.SetOutput(previous)
	for _, sample := range []struct {
		device, session, source string
		seqs                    []uint64
		want                    uint64
	}{
		{"device-a", "session-a", "windows", []uint64{10, 11}, 11},
		{"device-a", "session-a", "windows", []uint64{10, 11}, 11},
		{"device-a", "session-a", "windows", []uint64{11, 12}, 12},
		{"device-a", "session-b", "windows", []uint64{1}, 1},
		{"device-b", "session-a", "android", []uint64{1}, 1},
		// Each source has its own sequence within the same device/session.
		{"device-a", "session-a", "android", []uint64{1}, 1},
		{"device-a", "session-a", "android", []uint64{1}, 1},
	} {
		if got := diagAck(t, diagRequest(t, hub, http.MethodPost, "/v1/diag-log", token, diagBody(sample.device, sample.session, sample.source, sample.seqs...))); got != sample.want {
			t.Fatalf("ack=%d want=%d", got, sample.want)
		}
	}
	get := func(query string) string {
		t.Helper()
		out := diagRequest(t, hub, http.MethodGet, "/v1/diag-log?lines=100&"+query, token, nil)
		if out.Code != http.StatusOK {
			t.Fatal(out.Code, out.Body.String())
		}
		return out.Body.String()
	}
	if rows := get(""); strings.Count(rows, "\n") != 6 {
		t.Fatalf("duplicates persisted: %s", rows)
	}
	for _, sample := range []struct {
		filter string
		count  int
	}{{"device=device-a", 5}, {"session=session-a", 5}, {"source=windows", 4}, {"source=android", 2}, {"device=device-a&session=session-a&source=windows", 3}, {"device=device-a&session=session-a&source=android", 1}, {"device=missing", 0}} {
		if rows := get(sample.filter); strings.Count(rows, "\n") != sample.count {
			t.Fatalf("filter %s: %s", sample.filter, rows)
		}
	}
	rows := get("device=device-a&session=session-a&source=windows")
	for _, field := range []string{"event_at=2026-12-16T12:20:30.123Z", "received_at=", `source="windows"`, `device="device-a"`, `device_name="测试电脑 One"`, `session="session-a"`, "seq=10", "seq=11", "seq=12"} {
		if !strings.Contains(rows, field) {
			t.Errorf("missing %s in %s", field, rows)
		}
	}
	if strings.Count(journal.String(), "DIAG_EVENT") != 6 || !strings.Contains(journal.String(), `device="device-a"`) {
		t.Fatalf("journal missing identity or duplicated: %s", journal.String())
	}
	// Simulate a server restart. Cursor state and log rows must survive it.
	hub = &publicHub{stateDir: dir, config: publicConfig{EnrollmentToken: token}}
	if got := diagAck(t, diagRequest(t, hub, http.MethodPost, "/v1/diag-log", token, diagBody("device-a", "session-a", "windows", 10, 11, 12))); got != 12 {
		t.Fatal(got)
	}
	if got := diagAck(t, diagRequest(t, hub, http.MethodPost, "/v1/diag-log", token, diagBody("device-a", "session-a", "android", 1))); got != 1 {
		t.Fatal(got)
	}
	if rows := get(""); strings.Count(rows, "\n") != 6 {
		t.Fatalf("restart repeated rows: %s", rows)
	}
	// Recover the append if the process died before replacing cursor state.
	if err := os.Remove(filepath.Join(dir, "diag-logs", "diag-cursors.json")); err != nil {
		t.Fatal(err)
	}
	hub = &publicHub{stateDir: dir, config: publicConfig{EnrollmentToken: token}}
	if got := diagAck(t, diagRequest(t, hub, http.MethodPost, "/v1/diag-log", token, diagBody("device-a", "session-a", "windows", 12))); got != 12 {
		t.Fatal(got)
	}
	if got := diagAck(t, diagRequest(t, hub, http.MethodPost, "/v1/diag-log", token, diagBody("device-a", "session-a", "android", 1))); got != 1 {
		t.Fatal(got)
	}
	if rows := get(""); strings.Count(rows, "\n") != 6 {
		t.Fatalf("recovery repeated rows: %s", rows)
	}
}

func TestDiagEventsValidationAndScrub(t *testing.T) {
	token := secret()
	hub := &publicHub{stateDir: t.TempDir(), config: publicConfig{EnrollmentToken: token}}
	for _, change := range []func(map[string]any){
		func(v map[string]any) { v["source"] = "" }, func(v map[string]any) { v["source"] = "windows\nforged" }, func(v map[string]any) { v["device"] = strings.Repeat("a", 49) },
		func(v map[string]any) { v["session"] = "" }, func(v map[string]any) { v["session"] = "../session" }, func(v map[string]any) { v["device_name"] = strings.Repeat("名", 81) }, func(v map[string]any) { v["device_name"] = "name\nforged" },
		func(v map[string]any) { v["events"] = nil }, func(v map[string]any) { v["events"] = []diagEvent{} }, func(v map[string]any) {
			v["events"] = []diagEvent{{Seq: 0, At: time.Now().Format(time.RFC3339), Line: "x"}}
		},
		func(v map[string]any) { v["events"] = []diagEvent{{Seq: 1, At: "yesterday", Line: "x"}} },
		func(v map[string]any) {
			v["events"] = []diagEvent{{Seq: 1, At: "9999-12-31T23:59:59-23:00", Line: "x"}}
		},
		func(v map[string]any) {
			v["events"] = []diagEvent{{Seq: 1, At: time.Now().Format(time.RFC3339), Line: "\n\t"}}
		}, func(v map[string]any) {
			v["events"] = []diagEvent{{Seq: 1, At: time.Now().Format(time.RFC3339), Line: strings.Repeat("x", 401)}}
		},
		func(v map[string]any) {
			v["events"] = []diagEvent{{Seq: 2, At: time.Now().Format(time.RFC3339), Line: "a"}, {Seq: 1, At: time.Now().Format(time.RFC3339), Line: "b"}}
		},
		func(v map[string]any) { v["lines"] = []string{"mixed"} },
		func(v map[string]any) {
			events := make([]diagEvent, viewerLogLines+1)
			for i := range events {
				events[i] = diagEvent{Seq: uint64(i + 1), At: time.Now().Format(time.RFC3339), Line: "a"}
			}
			v["events"] = events
		},
	} {
		body := diagBody("device", "session", "windows", 1)
		change(body)
		out := diagRequest(t, hub, http.MethodPost, "/v1/diag-log", token, body)
		if out.Code != http.StatusBadRequest {
			t.Fatalf("invalid payload accepted: %d %s", out.Code, out.Body.String())
		}
	}
	if out := diagRequest(t, hub, http.MethodPost, "/v1/diag-log", token, strings.Repeat("x", diagRequestMax+1)); out.Code != http.StatusRequestEntityTooLarge {
		t.Fatal(out.Code)
	}
	if out := diagRequest(t, hub, http.MethodPost, "/v1/diag-log", token, "null"); out.Code != http.StatusBadRequest {
		t.Fatal("non-object upload accepted")
	}
	for _, query := range []string{"device=bad%0Aforged", "session=" + strings.Repeat("a", 97), "source=windows/../../", "lines=invalid"} {
		if out := diagRequest(t, hub, http.MethodGet, "/v1/diag-log?"+query, token, nil); out.Code != http.StatusBadRequest {
			t.Fatal(query, out.Code)
		}
	}
	body := diagBody("device", "session", "windows", 1)
	body["device_name"] = "Computer 203.0.113.4"
	body["events"] = []diagEvent{{Seq: 1, At: time.Now().Format(time.RFC3339), Line: "connect 203.0.113.7 via 2001:db8::1\n\tforged\u0085\u2028\u2029"}}
	diagAck(t, diagRequest(t, hub, http.MethodPost, "/v1/diag-log", token, body))
	out := diagRequest(t, hub, http.MethodGet, "/v1/diag-log", token, nil)
	for _, forbidden := range []string{"203.0.113.7", "203.0.113.4", "2001:db8::1", "\t", "\u0085", "\u2028", "\u2029"} {
		if strings.Contains(out.Body.String(), forbidden) {
			t.Fatalf("unscrubbed %s: %s", forbidden, out.Body.String())
		}
	}
	if strings.Count(out.Body.String(), "\n") != 1 || !strings.Contains(out.Body.String(), "x.x.x.x") || !strings.Contains(out.Body.String(), "x:x") {
		t.Fatal(out.Body.String())
	}
}

func TestDiagEventsConcurrentRetries(t *testing.T) {
	token := secret()
	hub := &publicHub{stateDir: t.TempDir(), config: publicConfig{EnrollmentToken: token}}
	var wg sync.WaitGroup
	for i := 0; i < 12; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			out := diagRequest(t, hub, http.MethodPost, "/v1/diag-log", token, diagBody("device", "session", "android", 1, 2))
			if out.Code != 200 {
				t.Errorf("retry status %d", out.Code)
			}
		}()
	}
	wg.Wait()
	out := diagRequest(t, hub, http.MethodGet, "/v1/diag-log", token, nil)
	if strings.Count(out.Body.String(), "\n") != 2 {
		t.Fatalf("concurrent duplicate rows: %s", out.Body.String())
	}
}

func TestDiagEventsWriteFailureAndPartialAppendRecovery(t *testing.T) {
	token := secret()
	dir := t.TempDir()
	hub := &publicHub{stateDir: dir, config: publicConfig{EnrollmentToken: token}}
	logDir := filepath.Join(dir, "diag-logs")
	if err := os.MkdirAll(filepath.Join(logDir, "diag-cursors.json.new"), 0755); err != nil {
		t.Fatal(err)
	}
	body := diagBody("device", "session", "windows", 1, 2)
	if out := diagRequest(t, hub, http.MethodPost, "/v1/diag-log", token, body); out.Code != http.StatusInternalServerError {
		t.Fatalf("failed state write acknowledged: %d", out.Code)
	}
	if err := os.Remove(filepath.Join(logDir, "diag-cursors.json.new")); err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(logDir, "diag-"+time.Now().UTC().Format("20060102")+".log")
	f, err := os.OpenFile(path, os.O_APPEND|os.O_WRONLY, 0600)
	if err != nil {
		t.Fatal(err)
	}
	if _, err = f.WriteString("{\"seq\":3"); err != nil {
		t.Fatal(err)
	}
	if err = f.Close(); err != nil {
		t.Fatal(err)
	}
	hub = &publicHub{stateDir: dir, config: publicConfig{EnrollmentToken: token}}
	if got := diagAck(t, diagRequest(t, hub, http.MethodPost, "/v1/diag-log", token, body)); got != 2 {
		t.Fatal(got)
	}
	out := diagRequest(t, hub, http.MethodGet, "/v1/diag-log", token, nil)
	if strings.Count(out.Body.String(), "\n") != 2 {
		t.Fatalf("failed-write retry duplicated rows: %s", out.Body.String())
	}
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.HasSuffix(data, []byte{'\n'}) {
		t.Fatal("partial tail survived recovery")
	}
	if err := os.WriteFile(filepath.Join(logDir, "diag-cursors.json"), []byte("corrupt"), 0600); err != nil {
		t.Fatal(err)
	}
	hub = &publicHub{stateDir: dir, config: publicConfig{EnrollmentToken: token}}
	if out := diagRequest(t, hub, http.MethodPost, "/v1/diag-log", token, diagBody("device", "session", "windows", 3)); out.Code != http.StatusInternalServerError {
		t.Fatal("corrupt cursor state silently reset")
	}
}

func TestDiagEventsCursorSurvivesDailyCompaction(t *testing.T) {
	dir := t.TempDir()
	hub := &publicHub{stateDir: dir}
	now := time.Date(2026, 12, 16, 23, 55, 0, 0, time.UTC)
	input := diagUpload{Source: "windows", Device: "device", Session: "session", Events: json.RawMessage(`[{"seq":1,"at":"2026-12-16T23:54:00Z","line":"first-committed"}]`)}
	records, _, err := input.records(now)
	if err != nil {
		t.Fatal(err)
	}
	stream := diagStream(input.Source, input.Device, input.Session)
	if through, err := hub.appendDiagRecords(records, stream, now); err != nil || through != 1 {
		t.Fatal(through, err)
	}
	path := filepath.Join(dir, "diag-logs", "diag-20261216.log")
	f, err := os.OpenFile(path, os.O_APPEND|os.O_WRONLY, 0600)
	if err != nil {
		t.Fatal(err)
	}
	info, err := f.Stat()
	if err != nil {
		t.Fatal(err)
	}
	// Fill with complete historical rows so compaction removes the first event.
	padding := bytes.Repeat([]byte{'x'}, diagLogFileMax-int(info.Size())-1)
	padding = append(padding, '\n')
	if _, err = f.Write(padding); err != nil {
		t.Fatal(err)
	}
	if err = f.Close(); err != nil {
		t.Fatal(err)
	}
	if err := appendDiagLog(dir, "desktop", "another", []string{"new-row"}, now); err != nil {
		t.Fatal(err)
	}
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if len(data) > diagLogFileMax || bytes.Contains(data, []byte("first-committed")) {
		t.Fatal("daily compaction failed")
	}
	hub = &publicHub{stateDir: dir}
	if through, err := hub.appendDiagRecords(records, stream, now); err != nil || through != 1 {
		t.Fatal(through, err)
	}
	after, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(data, after) {
		t.Fatal("compacted event was recreated by network retry")
	}
}

func TestDiagEventsUTCRetentionAndLegacyRows(t *testing.T) {
	dir := t.TempDir()
	hub := &publicHub{stateDir: dir}
	local := time.Date(2026, 12, 17, 1, 0, 0, 0, time.FixedZone("UTC+8", 8*3600))
	utc := local.UTC()
	for day := -8; day <= -1; day++ {
		if err := appendDiagLog(dir, "desktop", "legacy-device", []string{fmt.Sprintf("day-%d", day)}, utc.AddDate(0, 0, day)); err != nil {
			t.Fatal(err)
		}
	}
	input := diagUpload{Source: "android", Device: "device", Session: "session", Events: json.RawMessage(`[{"seq":1,"at":"2026-12-17T01:00:00+08:00","line":"current-event"}]`)}
	records, _, err := input.records(local)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := hub.appendDiagRecords(records, diagStream("android", "device", "session"), local); err != nil {
		t.Fatal(err)
	}
	names, err := os.ReadDir(filepath.Join(dir, "diag-logs"))
	if err != nil {
		t.Fatal(err)
	}
	var files int
	var total int64
	for _, entry := range names {
		info, err := entry.Info()
		if err != nil {
			t.Fatal(err)
		}
		total += info.Size()
		if strings.HasSuffix(entry.Name(), ".log") {
			files++
		}
		if entry.Name() == "diag-20261217.log" || entry.Name() < "diag-20261210.log" && strings.HasSuffix(entry.Name(), ".log") {
			t.Fatal("retention used local date", entry.Name())
		}
	}
	if files != 7 || total > diagLogTotalMax {
		t.Fatal(files, total)
	}
	if _, err := os.Stat(filepath.Join(dir, "diag-logs", "diag-20261216.log")); err != nil {
		t.Fatal(err)
	}
	rows, err := readDiagLogFiltered(dir, 100, local, diagFilter{Device: "legacy-device"})
	if err != nil || strings.Count(rows, "\n") != 6 || strings.Contains(rows, "current-event") {
		t.Fatal(rows, err)
	}
	// Text rows written by pre-upgrade servers still support source/device reads.
	path := filepath.Join(dir, "diag-logs", "diag-20261216.log")
	f, err := os.OpenFile(path, os.O_APPEND|os.O_WRONLY, 0600)
	if err != nil {
		t.Fatal(err)
	}
	if _, err = f.WriteString("12:00:00.000 [desktop/old-device] legacy-text\n"); err != nil {
		t.Fatal(err)
	}
	if err = f.Close(); err != nil {
		t.Fatal(err)
	}
	rows, err = readDiagLogFiltered(dir, 100, local, diagFilter{Device: "old-device", Source: "desktop"})
	if err != nil || !strings.Contains(rows, "legacy-text") || strings.Count(rows, "\n") != 1 {
		t.Fatal(rows, err)
	}
}

func TestDiagEventsCursorLimitAndExpiry(t *testing.T) {
	dir := t.TempDir()
	now := time.Date(2026, 12, 16, 10, 0, 0, 0, time.UTC)
	hub := &publicHub{stateDir: dir, diagCursors: map[string]diagCursor{}}
	for i := 0; i < diagCursorMax; i++ {
		hub.diagCursors[diagStream("android", fmt.Sprint(i), "session")] = diagCursor{Through: 1, Received: now}
	}
	input := diagUpload{Source: "android", Device: "new-device", Session: "session", Events: json.RawMessage(`[{"seq":1,"at":"2026-12-16T10:00:00Z","line":"new-event"}]`)}
	records, _, err := input.records(now)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := hub.appendDiagRecords(records, diagStream(input.Source, input.Device, input.Session), now); err != errDiagCursorLimit {
		t.Fatalf("cursor limit bypassed: %v", err)
	}
	for key, cursor := range hub.diagCursors {
		cursor.Received = now.AddDate(0, 0, -7)
		hub.diagCursors[key] = cursor
	}
	if through, err := hub.appendDiagRecords(records, diagStream(input.Source, input.Device, input.Session), now); err != nil || through != 1 {
		t.Fatal(through, err)
	}
	if len(hub.diagCursors) != 1 {
		t.Fatal("expired cursor state was not pruned")
	}
}

func gzipBytesForTest(t *testing.T, data []byte) []byte {
	t.Helper()
	var out bytes.Buffer
	gz := gzip.NewWriter(&out)
	if _, err := gz.Write(data); err != nil {
		t.Fatal(err)
	}
	if err := gz.Close(); err != nil {
		t.Fatal(err)
	}
	return out.Bytes()
}

func diagGzipRequest(t *testing.T, hub *publicHub, token string, raw []byte, encoding string) *httptest.ResponseRecorder {
	t.Helper()
	req := httptest.NewRequest(http.MethodPost, "/v1/diag-log", bytes.NewReader(raw))
	req.Header.Set("Content-Type", "application/json")
	if encoding != "" {
		req.Header.Set("Content-Encoding", encoding)
	}
	if token != "" {
		req.Header.Set("Authorization", "Bearer "+token)
	}
	out := httptest.NewRecorder()
	hub.handler().ServeHTTP(out, req)
	return out
}

func TestDiagGzipAndRejectCodes(t *testing.T) {
	dir := t.TempDir()
	token := secret()
	hub := &publicHub{config: publicConfig{EnrollmentToken: token}, stateDir: dir, rooms: map[string]*publicRoom{}}
	plain, err := json.Marshal(diagBody("gz-device", "gz-session", "android", 1, 2, 3))
	if err != nil {
		t.Fatal(err)
	}
	compressed := gzipBytesForTest(t, plain)
	if ack := diagAck(t, diagGzipRequest(t, hub, token, compressed, "gzip")); ack != 3 {
		t.Fatalf("unexpected gzip ack: %d", ack)
	}
	if out := diagGzipRequest(t, hub, token, []byte("not-gzip"), "gzip"); out.Code != http.StatusBadRequest {
		t.Fatalf("expected 400 for invalid gzip, got %d", out.Code)
	}
	if out := diagGzipRequest(t, hub, token, plain, "br"); out.Code != http.StatusUnsupportedMediaType {
		t.Fatalf("expected 415 for unsupported encoding, got %d", out.Code)
	}
	bomb := make([]byte, diagDecompressedMax+128)
	for i := range bomb {
		bomb[i] = 'a'
	}
	if out := diagGzipRequest(t, hub, token, gzipBytesForTest(t, bomb), "gzip"); out.Code != http.StatusRequestEntityTooLarge {
		t.Fatalf("expected 413 for gzip bomb, got %d", out.Code)
	}
}

func TestDiagCursorDebounceFlushAndLogRecovery(t *testing.T) {
	dir := t.TempDir()
	hub := &publicHub{stateDir: dir, diagCursors: map[string]diagCursor{}}
	t0 := time.Date(2026, 12, 20, 12, 0, 0, 0, time.UTC)
	stream := diagStream("android", "dev-1", "ses-1")
	send := func(at time.Time, seq uint64) uint64 {
		in := diagUpload{Source: "android", Device: "dev-1", Session: "ses-1", Events: json.RawMessage(fmt.Sprintf(`[{"seq":%d,"at":"2026-12-20T12:00:00Z","line":"ev-%d"}]`, seq, seq))}
		recs, _, err := in.records(at)
		if err != nil {
			t.Fatal(err)
		}
		got, err := hub.appendDiagRecords(recs, stream, at)
		if err != nil {
			t.Fatal(err)
		}
		return got
	}
	if got := send(t0, 1); got != 1 {
		t.Fatal(got)
	}
	if got := send(t0.Add(time.Second), 2); got != 2 {
		t.Fatal(got)
	}
	cursorPath := filepath.Join(dir, "diag-logs", "diag-cursors.json")
	rawBefore, err := os.ReadFile(cursorPath)
	if err != nil {
		t.Fatal(err)
	}
	var before map[string]diagCursor
	if err = json.Unmarshal(rawBefore, &before); err != nil {
		t.Fatal(err)
	}
	if before[stream].Through != 1 {
		t.Fatalf("expected debounced cursor disk value 1 before flush, got %d", before[stream].Through)
	}
	if err = hub.flushDiagCursors(t0.Add(2 * time.Second)); err != nil {
		t.Fatal(err)
	}
	rawAfter, err := os.ReadFile(cursorPath)
	if err != nil {
		t.Fatal(err)
	}
	var after map[string]diagCursor
	if err = json.Unmarshal(rawAfter, &after); err != nil {
		t.Fatal(err)
	}
	if after[stream].Through != 2 {
		t.Fatalf("expected flushed cursor value 2, got %d", after[stream].Through)
	}
	if err = os.Remove(cursorPath); err != nil {
		t.Fatal(err)
	}
	recovered := &publicHub{stateDir: dir}
	if err = recovered.loadDiagCursors(t0.Add(3 * time.Second)); err != nil {
		t.Fatal(err)
	}
	if recovered.diagCursors[stream].Through != 2 {
		t.Fatalf("expected recovered cursor 2 from log replay, got %d", recovered.diagCursors[stream].Through)
	}
}

func TestRoutineSamplesNeverReachJournalByDefault(t *testing.T) {
	t.Setenv("RDPPLUS_DIAG_JOURNAL", "")
	t.Setenv("RDPPLUS_DIAG_SAMPLES", "")
	hub := &publicHub{stateDir: t.TempDir(), config: publicConfig{EnrollmentToken: secret()}}
	var journal bytes.Buffer
	prev := log.Writer()
	log.SetOutput(&journal)
	defer log.SetOutput(prev)
	for _, source := range []string{"windows", "android", "host"} {
		for i := uint64(1); i <= 128; i++ {
			body := diagBody("device", "session", source, i)
			body["events"].([]diagEvent)[0].Line = "RDPT_SAMPLE path=relay4 fps=60"
			for attempt := 0; attempt < 2; attempt++ {
				if ack := diagAck(t, diagRequest(t, hub, "POST", "/v1/diag-log", hub.config.EnrollmentToken, body)); ack != i {
					t.Fatalf("%s: ack=%d want=%d", source, ack, i)
				}
			}
		}
	}
	if n := strings.Count(journal.String(), "DIAG_EVENT"); n != 0 {
		t.Errorf("routine DIAG_EVENT writes=%d bytes=%d", n, journal.Len())
	}
	assertNoSampleRows(t, hub.stateDir)
}

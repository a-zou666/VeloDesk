package main

import (
	"bufio"
	"bytes"
	"compress/gzip"
	"context"
	"crypto/rand"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"os"
	"path/filepath"
	"regexp"
	"runtime"
	"strings"
	"time"
)

func diagRequestWithRetry(req desktopDiagnosticRequest, method, path, body string) (int, string, error) {
	var (
		code int
		resp string
		err  error
	)
	for attempt := 0; attempt < 3; attempt++ {
		code, resp, err = req(method, path, body)
		if err == nil && code != 429 && (code < 500 || code > 599) {
			return code, resp, nil
		}
		if attempt < 2 {
			time.Sleep(time.Duration(attempt*800+400) * time.Millisecond)
		}
	}
	return code, resp, err
}

func gzipJSONPayload(body []byte) ([]byte, bool) {
	if len(body) < 512 {
		return body, false
	}
	var out bytes.Buffer
	gz := gzip.NewWriter(&out)
	if _, err := gz.Write(body); err != nil {
		return body, false
	}
	if err := gz.Close(); err != nil || out.Len() >= len(body) {
		return body, false
	}
	return out.Bytes(), true
}

var diagnosticUUIDPattern = regexp.MustCompile(`^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$`)

func newDiagnosticUUID() (string, error) {
	var id [16]byte
	if _, err := rand.Read(id[:]); err != nil {
		return "", err
	}
	id[6] = id[6]&15 | 64
	id[8] = id[8]&63 | 128
	return fmt.Sprintf("%x-%x-%x-%x-%x", id[:4], id[4:6], id[6:8], id[8:10], id[10:]), nil
}

// A random installation identifier, independent of accounts, network interfaces and pairing keys.
// Linking a complete temporary file publishes the ID atomically across desktop and host processes.
func diagnosticDeviceID(directory string) (string, error) {
	if directory == "" {
		return "", errors.New("diagnostic identity directory unavailable")
	}
	path := filepath.Join(directory, "device-id.json")
	read := func() (string, error) {
		data, err := os.ReadFile(path)
		if err != nil {
			return "", err
		}
		var value struct {
			ID string `json:"id"`
		}
		if json.Unmarshal(data, &value) != nil || !diagnosticUUIDPattern.MatchString(value.ID) {
			return "", errors.New("invalid diagnostic device identity")
		}
		return value.ID, nil
	}
	if id, err := read(); err == nil {
		return id, nil
	} else if !os.IsNotExist(err) {
		return "", err
	}
	if err := os.MkdirAll(directory, 0700); err != nil {
		return "", err
	}
	if err := protectDirectory(directory); err != nil {
		return "", err
	}
	id, err := newDiagnosticUUID()
	if err != nil {
		return "", err
	}
	data, err := json.Marshal(map[string]string{"id": id})
	if err != nil {
		return "", err
	}
	temp, err := os.CreateTemp(directory, ".device-id-")
	if err != nil {
		return "", err
	}
	defer os.Remove(temp.Name())
	if _, err = temp.Write(data); err != nil {
		temp.Close()
		return "", err
	}
	if err = temp.Sync(); err != nil {
		temp.Close()
		return "", err
	}
	if err = temp.Close(); err != nil {
		return "", err
	}
	if err = os.Link(temp.Name(), path); err != nil && !os.IsExist(err) {
		return "", err
	}
	return read()
}

type desktopDiagnosticEvent struct {
	Seq  uint64 `json:"seq"`
	At   string `json:"at"`
	Line string `json:"line"`
}

// Only structured statistics and enumerated state fields can leave the native viewer.
// Free text errors, clipboard contents, input, addresses and SDP have no allowed fields.
func validateDesktopDiagnosticEvents(events []desktopDiagnosticEvent) error {
	if len(events) == 0 || len(events) > 120 {
		return errors.New("invalid diagnostic event batch")
	}
	previous := uint64(0)
	for _, event := range events {
		if event.Seq == 0 || event.Seq <= previous {
			return errors.New("invalid diagnostic event sequence")
		}
		previous = event.Seq
		at, err := time.Parse(time.RFC3339Nano, event.At)
		if err != nil || at.Location() != time.UTC {
			return errors.New("invalid diagnostic event timestamp")
		}
		if len(event.Line) == 0 || len(event.Line) > 400 || strings.ContainsAny(event.Line, "\r\n") || !safeDesktopDiagnosticLine(event.Line) {
			return errors.New("invalid diagnostic event fields")
		}
	}
	return nil
}

func filterDesktopDiagnosticEvents(events []desktopDiagnosticEvent) []desktopDiagnosticEvent {
	valid := make([]desktopDiagnosticEvent, 0, len(events))
	var previous uint64
	for _, event := range events {
		if event.Seq == 0 || event.Seq <= previous || len(event.Line) == 0 || len(event.Line) > 400 || strings.ContainsAny(event.Line, "\r\n") || !safeDesktopDiagnosticLine(event.Line) {
			log.Printf("VIEWER_DIAG invalid_event_skipped seq=%d", event.Seq)
			continue
		}
		if at, err := time.Parse(time.RFC3339Nano, event.At); err != nil || at.Location() != time.UTC {
			log.Printf("VIEWER_DIAG invalid_event_skipped seq=%d", event.Seq)
			continue
		}
		valid = append(valid, event)
		previous = event.Seq
	}
	return valid
}

var diagnosticNumber = regexp.MustCompile(`^-?[0-9]+(?:\.[0-9]+)?$`)
var diagnosticLabel = regexp.MustCompile(`^[a-zA-Z0-9_-]{1,40}$`)

func safeDesktopDiagnosticLine(line string) bool {
	fields := strings.Fields(line)
	if len(fields) == 0 {
		return false
	}
	switch fields[0] {
	case "VIEWER_SESSION_OPEN", "VIEWER_STATE", "VIEWER_DISCONNECTED", "VIEWER_CONNECTED", "VIEWER_CONNECTING", "VIEWER_RECONNECTING", "VIEWER_FAILED", "VIEWER_RELAY_READY", "VIEWER_SAMPLE", "VIEWER_MEDIA_SAMPLE", "ANOMALY_VIEWER_HEALTH", "RECOVERED_VIEWER_HEALTH", "ANOMALY_DIAG_OVERFLOW", "RDPT_BEGIN", "RDPT_ACTIVE", "RDPT_STOP", "RDPT_SUSPECT", "RDPT_RECOVERED", "RDPT_GIVE_UP", "RDPT_FALLBACK_BEGIN", "RDPT_FALLBACK_READY", "RDPT_FALLBACK_FRAME", "ANOMALY_WEAK_NET":
	default:
		return false
	}
	for _, field := range fields[1:] {
		key, value, ok := strings.Cut(field, "=")
		if !ok {
			return false
		}
		switch key {
		case "rtt", "rtt_ms", "fps", "mbps", "jitter_ms", "decode_ms", "input_ms", "lost", "packets", "dropped", "received", "presented", "width", "height", "state", "network_health", "reconnects", "frozen", "elapsed_ms", "silent_ms", "queue_ms", "frames", "active", "locked", "after_ms", "loss_pct", "discarded", "audio_packets_received", "audio_samples_received", "audio_energy", "audio_playout":
			if value != "-" && !diagnosticNumber.MatchString(value) {
				return false
			}
		case "path":
			if value != "relay" && value != "relay4" && value != "relay6" && value != "unknown" && value != "-" {
				return false
			}
		case "phase", "reason", "relay", "media", "presentation", "source":
			if !diagnosticLabel.MatchString(value) {
				return false
			}
		default:
			return false
		}
	}
	return true
}

func (d *desktopBridge) uploadViewerDiagnostics(in desktopRequest) (any, error) {
	in.Events = filterDesktopDiagnosticEvents(in.Events)
	if len(in.Events) == 0 {
		return nil, errors.New("diagnostic batch contains no valid events")
	}
	d.mu.Lock()
	pair := d.viewers[in.Handle]
	if pair == nil {
		d.mu.Unlock()
		return nil, errors.New("diagnostic session is closed")
	}
	session, scope := pair.diagnosticSession, diagnosticServerScope(pair.remote)
	if d.diagnosticUploads == nil {
		var err error
		d.diagnosticUploads, err = newDesktopDiagnosticUploads(filepath.Dir(d.profilePath))
		if err != nil {
			d.mu.Unlock()
			return nil, err
		}
	}
	uploader := d.diagnosticUploads
	d.mu.Unlock()
	if !diagnosticUUIDPattern.MatchString(in.DiagnosticSession) || in.DiagnosticSession != session {
		return nil, errors.New("diagnostic session unavailable")
	}
	through, err := uploader.enqueue(scope, in.DiagnosticSession, in.Events)
	if err != nil {
		return nil, err
	}
	// queuedThrough confirms durable local storage. Only the uploader consumes the remote ACK.
	return map[string]any{"queuedThrough": through}, nil
}

func (d *desktopBridge) uploadDiagnosticsNow() (int, error) {
	d.mu.Lock()
	if d.diagnosticUploads == nil {
		u, err := newDesktopDiagnosticUploads(filepath.Dir(d.profilePath))
		if err != nil {
			d.mu.Unlock()
			return 0, err
		}
		d.diagnosticUploads = u
	}
	u := d.diagnosticUploads
	remote := d.remote
	pairs := make([]viewerPair, 0, len(d.viewers))
	for _, pair := range d.viewers {
		pairs = append(pairs, *pair)
	}
	profilePath, sessionDir := d.profilePath, d.sessionDir
	profile, err := readProfile(profilePath)
	d.mu.Unlock()
	if err != nil {
		return 0, err
	}
	contexts := map[string]desktopDiagnosticRequest{}
	if remote != nil && profile.Token != "" {
		token := profile.Token
		rawReq := func(method, path, body string) (int, string, error) {
			payload, zipped := gzipJSONPayload([]byte(body))
			if zipped {
				return remote.requestEncoding(method, path, token, string(payload), "gzip")
			}
			return remote.request(method, path, token, body)
		}
		contexts[diagnosticServerScope(remote)] = func(method, path, body string) (int, string, error) {
			return diagRequestWithRetry(rawReq, method, path, body)
		}
	}
	for _, pair := range pairs {
		pairReq := pair.request
		contexts[diagnosticServerScope(pair.remote)] = func(method, path, body string) (int, string, error) {
			return diagRequestWithRetry(pairReq, method, path, body)
		}
	}
	if len(contexts) == 0 {
		return 0, errors.New("no active account or room token for diagnostics")
	}
	before := 0
	u.mu.Lock()
	for _, s := range u.sessions {
		before += len(s.Events)
	}
	u.nextAttempt = time.Time{}
	u.mu.Unlock()
	var uploadErr error
	for {
		u.mu.Lock()
		u.nextAttempt = time.Time{}
		pending := 0
		for _, s := range u.sessions {
			pending += len(s.Events)
		}
		u.mu.Unlock()
		if pending == 0 {
			break
		}
		if err = u.flush(contexts, time.Now()); err != nil {
			uploadErr = err
			break
		}
		u.mu.Lock()
		after := 0
		for _, s := range u.sessions {
			after += len(s.Events)
		}
		u.mu.Unlock()
		if after >= pending {
			uploadErr = errors.New("diagnostic queue has pending events without matching credentials")
			break
		}
	}
	uploaded := before
	u.mu.Lock()
	remaining := 0
	for _, s := range u.sessions {
		remaining += len(s.Events)
	}
	u.mu.Unlock()
	uploaded -= remaining
	if uploadErr != nil {
		return uploaded, uploadErr
	}
	hostUploaded, err := uploadHostLogTail(contexts, remote, profilePath, sessionDir)
	if err != nil {
		return uploaded, err
	}
	return uploaded + hostUploaded, nil
}

// uploadDiagnosticsBounded keeps UI and shutdown callers from waiting on a
// slow diagnostics endpoint indefinitely. The upload worker may finish its
// current request after the caller's deadline; queued events remain durable.
func (d *desktopBridge) uploadDiagnosticsBounded(timeout time.Duration) (int, error) {
	type result struct {
		n   int
		err error
	}
	done := make(chan result, 1)
	go func() {
		n, err := d.uploadDiagnosticsNow()
		done <- result{n: n, err: err}
	}()
	ctx, cancel := context.WithTimeout(context.Background(), timeout)
	defer cancel()
	select {
	case r := <-done:
		return r.n, r.err
	case <-ctx.Done():
		return 0, ctx.Err()
	}
}

func uploadHostLogTail(contexts map[string]desktopDiagnosticRequest, remote *pinnedRemote, profilePath, sessionDir string) (int, error) {
	paths := []string{}
	if sessionDir != "" {
		paths = append(paths, filepath.Join(sessionDir, "rdpplus-host.exe.log"))
	}
	if runtime.GOOS == "windows" {
		programData := os.Getenv("ProgramData")
		if programData == "" {
			programData = `C:\ProgramData`
		}
		systemPath := filepath.Join(programData, "VeloDesk", "Host", "session", "rdpplus-host.exe.log")
		if len(paths) == 0 || !strings.EqualFold(paths[0], systemPath) {
			paths = append(paths, systemPath)
		}
	}
	if len(paths) == 0 {
		return 0, nil
	}
	events := make([]hostDiagnosticEvent, 0, 60)
	session, err := newDiagnosticUUID()
	if err != nil {
		return 0, err
	}
	device, err := diagnosticDeviceID(filepath.Dir(profilePath))
	if err != nil {
		return 0, err
	}
	seq := uint64(0)
	uploaded := 0
	flush := func() error {
		if len(events) == 0 {
			return nil
		}
		var request desktopDiagnosticRequest
		if remote != nil {
			request = contexts[diagnosticServerScope(remote)]
		}
		if request == nil {
			for _, pairRequest := range contexts {
				request = pairRequest
				break
			}
		}
		if request == nil {
			return errors.New("no active token for host diagnostics")
		}
		body, e := json.Marshal(map[string]any{"source": "windows-host", "device": device, "device_name": diagnosticDeviceName(), "session": session, "events": events})
		if e != nil {
			return e
		}
		code, response, e := request("POST", "/v1/diag-log", string(body))
		if e != nil {
			return e
		}
		if code != 200 {
			return fmt.Errorf("host diagnostic upload HTTP %d", code)
		}
		var ack struct {
			AcceptedThrough uint64 `json:"acceptedThrough"`
		}
		if e = json.Unmarshal([]byte(response), &ack); e != nil {
			return e
		}
		if ack.AcceptedThrough < events[len(events)-1].Seq {
			return errors.New("host diagnostic upload incomplete acknowledgement")
		}
		uploaded += len(events)
		events = events[:0]
		return nil
	}
	for pathIndex, path := range paths {
		file, openErr := os.Open(path)
		if openErr != nil {
			if os.IsNotExist(openErr) || pathIndex > 0 {
				continue
			}
			return uploaded, openErr
		}
		openErr = scanCommittedHostLogRows(file, func(row []byte) error {
			clean, at, keep := hostDiagnosticLine(string(row), time.Now())
			if !keep {
				return nil
			}
			seq++
			events = append(events, hostDiagnosticEvent{Seq: seq, At: at.UTC().Format(time.RFC3339Nano), Line: clean})
			if len(events) == 60 {
				return flush()
			}
			return nil
		})
		closeErr := file.Close()
		if openErr != nil {
			return uploaded, openErr
		}
		if closeErr != nil {
			return uploaded, closeErr
		}
	}
	if err = flush(); err != nil {
		return uploaded, err
	}
	return uploaded, nil
}

func scanCommittedHostLogRows(file *os.File, fn func([]byte) error) error {
	reader := bufio.NewReaderSize(file, 32<<10)
	var row []byte
	tooLong := false
	for {
		part, err := reader.ReadSlice('\n')
		if len(part) > 0 {
			if !tooLong {
				if len(row)+len(part) > diagRequestMax {
					tooLong = true
					row = nil
				} else {
					row = append(row, part...)
				}
			}
		}
		if err == bufio.ErrBufferFull {
			continue
		}
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return err
		}
		if !tooLong && len(row) > 1 {
			if err := fn(row[:len(row)-1]); err != nil {
				return err
			}
		}
		row = nil
		tooLong = false
	}
}

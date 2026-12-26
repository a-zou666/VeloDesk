package main

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"
)

const desktopDiagnosticQueueLimit = 2048

type desktopDiagnosticSession struct {
	Scope   string                   `json:"scope"`
	Session string                   `json:"session"`
	LastSeq uint64                   `json:"last_seq"`
	Updated time.Time                `json:"updated"`
	Events  []desktopDiagnosticEvent `json:"events"`
}

// Only diagnostic metadata is persisted. Authentication is resolved from a live
// pairing context or the existing account profile for this exact server and pin.
type desktopDiagnosticUploads struct {
	mu              sync.Mutex
	path, directory string
	sessions        []desktopDiagnosticSession
	nextAttempt     time.Time
	backoff         time.Duration
}

func diagnosticServerScope(remote *pinnedRemote) string {
	hash := sha256.Sum256([]byte(remote.config.Server + "\n" + remote.config.Pin))
	return hex.EncodeToString(hash[:])
}

func newDesktopDiagnosticUploads(directory string) (*desktopDiagnosticUploads, error) {
	if directory == "" {
		return nil, errors.New("diagnostic spool directory unavailable")
	}
	u := &desktopDiagnosticUploads{path: filepath.Join(directory, "viewer-telemetry.json"), directory: directory, backoff: time.Second}
	data, err := os.ReadFile(u.path)
	if errors.Is(err, os.ErrNotExist) {
		return u, nil
	}
	if err != nil {
		return nil, err
	}
	if len(data) > 2<<20 {
		_ = quarantineDiagFile(u.path)
		log.Printf("ANOMALY_DIAG_CORRUPT source=viewer_telemetry reason=too_large")
		return u, nil
	}
	if err = json.Unmarshal(data, &u.sessions); err != nil {
		_ = quarantineDiagFile(u.path)
		log.Printf("ANOMALY_DIAG_CORRUPT source=viewer_telemetry reason=invalid_json")
		return u, nil
	}
	total := 0
	for _, s := range u.sessions {
		if len(s.Scope) != 64 || !diagnosticUUIDPattern.MatchString(s.Session) {
			_ = quarantineDiagFile(u.path)
			log.Printf("ANOMALY_DIAG_CORRUPT source=viewer_telemetry reason=invalid_session")
			return &desktopDiagnosticUploads{path: u.path, directory: directory, backoff: time.Second}, nil
		}
		if _, err = hex.DecodeString(s.Scope); err != nil {
			_ = quarantineDiagFile(u.path)
			log.Printf("ANOMALY_DIAG_CORRUPT source=viewer_telemetry reason=invalid_scope")
			return &desktopDiagnosticUploads{path: u.path, directory: directory, backoff: time.Second}, nil
		}
		for i := 0; i < len(s.Events); i += 120 {
			if err = validateDesktopDiagnosticEvents(s.Events[i:min(i+120, len(s.Events))]); err != nil {
				_ = quarantineDiagFile(u.path)
				log.Printf("ANOMALY_DIAG_CORRUPT source=viewer_telemetry reason=invalid_events")
				return &desktopDiagnosticUploads{path: u.path, directory: directory, backoff: time.Second}, nil
			}
		}
		var seq uint64
		for _, event := range s.Events {
			if event.Seq <= seq || event.Seq > s.LastSeq {
				_ = quarantineDiagFile(u.path)
				log.Printf("ANOMALY_DIAG_CORRUPT source=viewer_telemetry reason=invalid_sequence")
				return &desktopDiagnosticUploads{path: u.path, directory: directory, backoff: time.Second}, nil
			}
			seq = event.Seq
		}
		total += len(s.Events)
	}
	if total > desktopDiagnosticQueueLimit || len(u.sessions) > desktopDiagnosticQueueLimit+128 {
		_ = quarantineDiagFile(u.path)
		log.Printf("ANOMALY_DIAG_CORRUPT source=viewer_telemetry reason=queue_limit")
		return &desktopDiagnosticUploads{path: u.path, directory: directory, backoff: time.Second}, nil
	}
	return u, nil
}

func quarantineDiagFile(path string) error {
	target := path + ".corrupt"
	if _, err := os.Stat(target); err == nil {
		target = fmt.Sprintf("%s.%d.corrupt", path, time.Now().UnixNano())
	}
	return os.Rename(path, target)
}

func (u *desktopDiagnosticUploads) saveLocked() error {
	if err := os.MkdirAll(u.directory, 0700); err != nil {
		return err
	}
	if err := protectDirectory(u.directory); err != nil {
		return err
	}
	data, err := json.Marshal(u.sessions)
	if err != nil {
		return err
	}
	f, err := os.CreateTemp(u.directory, ".viewer-telemetry-")
	if err != nil {
		return err
	}
	defer os.Remove(f.Name())
	if _, err = f.Write(data); err != nil {
		f.Close()
		return err
	}
	if err = f.Sync(); err != nil {
		f.Close()
		return err
	}
	if err = f.Close(); err != nil {
		return err
	}
	return replacePrivateFile(f.Name(), u.path)
}

func (u *desktopDiagnosticUploads) enqueue(scope, session string, events []desktopDiagnosticEvent) (uint64, error) {
	u.mu.Lock()
	defer u.mu.Unlock()
	index := -1
	for i := range u.sessions {
		if u.sessions[i].Scope == scope && u.sessions[i].Session == session {
			index = i
			break
		}
	}
	if index < 0 {
		u.sessions = append(u.sessions, desktopDiagnosticSession{Scope: scope, Session: session})
		index = len(u.sessions) - 1
	}
	s := &u.sessions[index]
	for _, event := range events {
		if event.Seq <= s.LastSeq {
			continue
		}
		s.Events = append(s.Events, event)
		s.LastSeq = event.Seq
		if u.backoff == time.Second && event.Line != "" && !strings.HasPrefix(event.Line, "VIEWER_SAMPLE ") && !strings.HasPrefix(event.Line, "VIEWER_MEDIA_SAMPLE ") {
			u.nextAttempt = time.Time{}
		}
	}
	s.Updated = time.Now().UTC()
	total := 0
	for _, s := range u.sessions {
		total += len(s.Events)
	}
	dropped := 0
	for total > desktopDiagnosticQueueLimit {
		oldest := -1
		for i := range u.sessions {
			if len(u.sessions[i].Events) > 0 && (oldest < 0 || u.sessions[i].Events[0].At < u.sessions[oldest].Events[0].At) {
				oldest = i
			}
		}
		u.sessions[oldest].Events = u.sessions[oldest].Events[1:]
		total--
		dropped++
	}
	if dropped > 0 {
		s = &u.sessions[index]
		if len(s.Events) > 0 {
			s.Events[len(s.Events)-1].Line = fmt.Sprintf("ANOMALY_DIAG_OVERFLOW dropped=%d", dropped)
		}
		log.Printf("VIEWER_DIAG queue_full dropped=%d", dropped)
	}
	// Retain deduplication cursors for the latest completed sessions.
	completed := 0
	for _, s := range u.sessions {
		if len(s.Events) == 0 {
			completed++
		}
	}
	if completed > 128 {
		sort.SliceStable(u.sessions, func(i, j int) bool { return u.sessions[i].Updated.Before(u.sessions[j].Updated) })
		kept := u.sessions[:0]
		for _, s := range u.sessions {
			if len(s.Events) == 0 && completed > 128 {
				completed--
				continue
			}
			kept = append(kept, s)
		}
		u.sessions = kept
	}
	if err := u.saveLocked(); err != nil {
		return 0, err
	}
	return events[len(events)-1].Seq, nil
}

type desktopDiagnosticRequest func(method, path, body string) (int, string, error)

func (u *desktopDiagnosticUploads) flush(contexts map[string]desktopDiagnosticRequest, now time.Time) error {
	u.mu.Lock()
	if now.Before(u.nextAttempt) {
		u.mu.Unlock()
		return nil
	}
	var session desktopDiagnosticSession
	var request desktopDiagnosticRequest
	for _, s := range u.sessions {
		if len(s.Events) > 0 && contexts[s.Scope] != nil {
			session = s
			session.Events = append([]desktopDiagnosticEvent(nil), s.Events[:min(60, len(s.Events))]...)
			request = contexts[s.Scope]
			break
		}
	}
	if request == nil {
		u.mu.Unlock()
		return nil
	}
	u.mu.Unlock()
	device, err := diagnosticDeviceID(u.directory)
	if err != nil {
		return err
	}
	payload, err := json.Marshal(map[string]any{"source": "windows-viewer", "device": device, "device_name": diagnosticDeviceName(), "session": session.Session, "events": session.Events})
	if err != nil {
		return err
	}
	code, body, err := request("POST", "/v1/diag-log", string(payload))
	var ack struct {
		AcceptedThrough uint64 `json:"acceptedThrough"`
	}
	if err == nil && code != 200 {
		err = fmt.Errorf("viewer diagnostic upload HTTP %d", code)
	}
	if err == nil {
		err = json.Unmarshal([]byte(body), &ack)
	}
	if err == nil && ack.AcceptedThrough < session.Events[len(session.Events)-1].Seq {
		err = errors.New("viewer diagnostic upload incomplete acknowledgement")
	}
	u.mu.Lock()
	defer u.mu.Unlock()
	if err != nil {
		u.nextAttempt = now.Add(u.backoff)
		u.backoff = min(30*time.Second, u.backoff*2)
		return err
	}
	for i := range u.sessions {
		s := &u.sessions[i]
		if s.Scope != session.Scope || s.Session != session.Session {
			continue
		}
		kept := s.Events[:0]
		for _, event := range s.Events {
			if event.Seq > ack.AcceptedThrough {
				kept = append(kept, event)
			}
		}
		s.Events = kept
		break
	}
	u.backoff = time.Second
	remaining := false
	for _, s := range u.sessions {
		if len(s.Events) > 0 {
			remaining = true
			break
		}
	}
	if remaining {
		u.nextAttempt = time.Time{}
	} else {
		u.nextAttempt = now.Add(5 * time.Second)
	}
	return u.saveLocked()
}

func (d *desktopBridge) runDesktopDiagnosticUploads(done <-chan struct{}) {
	ticker := time.NewTicker(time.Second)
	defer ticker.Stop()
	for {
		select {
		case <-done:
			return
		case <-ticker.C:
		}
		d.mu.Lock()
		if d.diagnosticUploads == nil {
			var err error
			d.diagnosticUploads, err = newDesktopDiagnosticUploads(filepath.Dir(d.profilePath))
			if err != nil {
				d.mu.Unlock()
				log.Printf("VIEWER_DIAG spool_failed error=%v", err)
				continue
			}
		}
		u := d.diagnosticUploads
		active := map[string]bool{}
		contexts := map[string]desktopDiagnosticRequest{}
		for _, pair := range d.viewers {
			active[pair.diagnosticSession] = true
			contexts[diagnosticServerScope(pair.remote)] = pair.request
		}
		remote := d.remote
		var profile clientProfile
		var profileErr error
		if remote != nil {
			profile, profileErr = readProfile(d.profilePath)
		}
		d.mu.Unlock()
		if err := u.importPending(active); err != nil {
			log.Printf("VIEWER_DIAG import_failed error=%v", err)
		}
		if remote != nil {
			if profileErr != nil {
				log.Printf("VIEWER_DIAG profile_failed error=%v", profileErr)
			} else if profile.Token != "" {
				token := profile.Token
				contexts[diagnosticServerScope(remote)] = func(method, path, body string) (int, string, error) { return remote.request(method, path, token, body) }
			}
		}
		if err := u.flush(contexts, time.Now()); err != nil {
			log.Printf("VIEWER_DIAG upload_failed error=%v", err)
		}
	}
}

// A crashed native UI can leave its last local batch before the bridge accepted it.
// Import inactive session files on startup even when no new viewer is opened.
func (u *desktopDiagnosticUploads) importPending(active map[string]bool) error {
	directory := filepath.Join(u.directory, "diagnostic-pending")
	entries, err := os.ReadDir(directory)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	var failures []error
	for _, entry := range entries {
		if entry.IsDir() || !strings.HasSuffix(entry.Name(), ".json") {
			continue
		}
		name := strings.TrimSuffix(entry.Name(), ".json")
		if len(name) != 101 || name[64] != '-' {
			continue
		}
		scope, session := name[:64], name[65:]
		if !diagnosticUUIDPattern.MatchString(session) || active[session] {
			continue
		}
		if _, err = hex.DecodeString(scope); err != nil {
			continue
		}
		path := filepath.Join(directory, entry.Name())
		info, err := entry.Info()
		if err != nil {
			failures = append(failures, err)
			continue
		}
		if info.Size() > 2<<20 {
			failures = append(failures, errors.New("native diagnostic spool exceeds limit"))
			continue
		}
		data, err := os.ReadFile(path)
		if err != nil {
			failures = append(failures, err)
			continue
		}
		var spool struct {
			Scope   string                   `json:"scope"`
			Session string                   `json:"session"`
			Next    uint64                   `json:"next"`
			Events  []desktopDiagnosticEvent `json:"events"`
		}
		if err = json.Unmarshal(data, &spool); err != nil {
			failures = append(failures, err)
			continue
		}
		if spool.Scope != scope || spool.Session != session || len(spool.Events) > desktopDiagnosticQueueLimit {
			failures = append(failures, errors.New("invalid native diagnostic spool"))
			continue
		}
		valid := true
		var last uint64
		for i := 0; i < len(spool.Events); i += 120 {
			if err = validateDesktopDiagnosticEvents(spool.Events[i:min(i+120, len(spool.Events))]); err != nil {
				failures = append(failures, err)
				valid = false
				break
			}
		}
		for _, event := range spool.Events {
			if event.Seq <= last || event.Seq > spool.Next {
				valid = false
				failures = append(failures, errors.New("invalid native diagnostic spool sequence"))
				break
			}
			last = event.Seq
		}
		if !valid {
			continue
		}
		for i := 0; i < len(spool.Events); i += 120 {
			if _, err = u.enqueue(scope, session, spool.Events[i:min(i+120, len(spool.Events))]); err != nil {
				failures = append(failures, err)
				valid = false
				break
			}
		}
		if valid {
			if err = os.Remove(path); err != nil {
				failures = append(failures, err)
			}
		}
	}
	return errors.Join(failures...)
}

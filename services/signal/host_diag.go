package main

import (
	"bufio"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"time"
)

const hostDiagnosticQueueLimit = 2048

var hostDiagnosticSecret = regexp.MustCompile(`(?i)(\bauthorization\b\s*[=:]\s*(?:bearer\s+)?|\b(?:token|key|api[_-]?key|password|passwd|secret)\b\s*[=:]\s*|\bbearer\s+)[^\s,;]+`)

type hostDiagnosticEvent struct {
	Seq  uint64 `json:"seq"`
	At   string `json:"at"`
	Line string `json:"line"`
}

// The cursor and pending events are persisted together. No credentials enter this file.
type hostDiagnosticState struct {
	Server  string                `json:"server"`
	Session string                `json:"session"`
	Offset  int64                 `json:"offset"`
	Next    uint64                `json:"next"`
	Events  []hostDiagnosticEvent `json:"events"`
}

func loadHostDiagnosticState(path string) (hostDiagnosticState, error) {
	var state hostDiagnosticState
	data, err := os.ReadFile(path)
	if errors.Is(err, os.ErrNotExist) {
		state.Session, err = newDiagnosticUUID()
		return state, err
	}
	if err != nil {
		return state, err
	}
	if len(data) > 2<<20 {
		return state, errors.New("host diagnostic spool exceeds limit")
	}
	if err = json.Unmarshal(data, &state); err != nil {
		return state, err
	}
	if !diagnosticUUIDPattern.MatchString(state.Session) || state.Offset < 0 || len(state.Events) > hostDiagnosticQueueLimit {
		return state, errors.New("invalid host diagnostic spool")
	}
	var previous uint64
	for _, event := range state.Events {
		if event.Seq <= previous || event.Seq > state.Next {
			return state, errors.New("invalid host diagnostic sequence")
		}
		if _, err = time.Parse(time.RFC3339Nano, event.At); err != nil {
			return state, err
		}
		previous = event.Seq
	}
	return state, nil
}

func (s *hostDiagnosticState) save(path string) error {
	data, err := json.Marshal(s)
	if err != nil {
		return err
	}
	temporary := path + ".new"
	f, err := os.OpenFile(temporary, os.O_CREATE|os.O_TRUNC|os.O_WRONLY, 0600)
	if err != nil {
		return err
	}
	if _, err = f.Write(data); err != nil {
		f.Close()
		os.Remove(temporary)
		return err
	}
	if err = f.Sync(); err != nil {
		f.Close()
		os.Remove(temporary)
		return err
	}
	if err = f.Close(); err != nil {
		os.Remove(temporary)
		return err
	}
	if err = replacePrivateFile(temporary, path); err != nil {
		os.Remove(temporary)
		return err
	}
	return nil
}

func (s *hostDiagnosticState) add(line string, at time.Time) {
	s.Next++
	s.Events = append(s.Events, hostDiagnosticEvent{Seq: s.Next, At: at.UTC().Format(time.RFC3339Nano), Line: line})
	if len(s.Events) > hostDiagnosticQueueLimit {
		dropped := len(s.Events) - hostDiagnosticQueueLimit + 1
		s.Events = s.Events[dropped:]
		s.Next++
		s.Events = append(s.Events, hostDiagnosticEvent{Seq: s.Next, At: at.UTC().Format(time.RFC3339Nano), Line: fmt.Sprintf("ANOMALY_DIAG_OVERFLOW dropped=%d", dropped)})
		log.Printf("HOST_DIAG queue_full dropped=%d", dropped)
	}
}

// Only known media and lifecycle records are admitted. Input, clipboard, SDP and
// candidate descriptions are excluded before a record can enter the queue.
func hostDiagnosticLine(line string, now time.Time) (string, time.Time, bool) {
	fields := strings.Fields(line)
	if len(fields) == 0 {
		return "", now, false
	}
	at := now
	if stamp, err := time.ParseInLocation("15:04:05.000", fields[0], now.Location()); err == nil {
		at = time.Date(now.Year(), now.Month(), now.Day(), stamp.Hour(), stamp.Minute(), stamp.Second(), stamp.Nanosecond(), now.Location())
		if at.After(now.Add(12 * time.Hour)) {
			at = at.AddDate(0, 0, -1)
		}
		fields = fields[1:]
	}
	if len(fields) == 0 {
		return "", at, false
	}
	switch fields[0] {
	case "RDPT", "RATE", "PATH_CAP", "CAPTURE", "HOST_PERMISSION", "CLIENT", "SESSION_TAKEOVER",
		"RDPT_STREAM", "RDPT_RELAY_CONFIG", "RDPT_RELAY_SELECTED", "RDPT_ENCODER", "RDPT_RFI", "RDPT_FALLBACK", "RDPT_STOP",
		"RDPT_ACTIVE", "RDPT_STARTUP_COMPATIBILITY", "LOOPBACK_AUDIO",
		"ANOMALY_HIGH_LOSS", "ANOMALY_QUEUE_SPIKE", "ANOMALY_INVALID_MIN_RESOLUTION",
		"ANOMALY_ENCODER_FALLBACK", "ANOMALY_LOW_RATE", "ANOMALY_CONGESTION_FLUSH", "ANOMALY_CLARITY_REFRESH":
		line := hostDiagnosticSecret.ReplaceAllString(strings.Join(fields, " "), "${1}[REDACTED]")
		return scrubViewerLine(line), at, true
	}
	return "", at, false
}

func (s *hostDiagnosticState) read(path string, now time.Time) (bool, bool, error) {
	f, err := os.Open(path)
	if errors.Is(err, os.ErrNotExist) {
		return false, false, nil
	}
	if err != nil {
		return false, false, err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return false, false, err
	}
	changed, urgent := false, false
	if info.Size() < s.Offset {
		s.Offset = 0
		s.add("ANOMALY_HOST_LOG_TRUNCATED", now)
		changed, urgent = true, true
	}
	if _, err = f.Seek(s.Offset, io.SeekStart); err != nil {
		return false, false, err
	}
	reader := bufio.NewReaderSize(f, 64<<10)
	var line []byte
	lineBytes := 0
	skipping := false
	consumed := int64(0)
	readChanged := false
	for {
		part, readErr := reader.ReadSlice('\n')
		consumed += int64(len(part))
		lineBytes += len(part)
		if !skipping && lineBytes <= 256<<10 {
			line = append(line, part...)
		} else {
			skipping = true
			line = nil
		}
		if readErr == bufio.ErrBufferFull {
			continue
		}
		if readErr != nil && readErr != io.EOF {
			return changed, urgent, readErr
		}
		if readErr == io.EOF && len(part) == 0 {
			break
		}
		if readErr == io.EOF { // retain an incomplete tail for the next poll
			break
		}
		if !skipping {
			raw := strings.TrimSuffix(string(line), "\n")
			scrubbed, at, keep := hostDiagnosticLine(raw, now)
			if !keep {
				line = nil
				lineBytes = 0
				skipping = false
				continue
			}
			s.add(scrubbed, at)
			if !strings.HasPrefix(scrubbed, "RDPT ") && !strings.HasPrefix(scrubbed, "RATE ") {
				urgent = true
			}
		}
		line = nil
		lineBytes = 0
		skipping = false
		s.Offset += consumed
		consumed = 0
		readChanged = true
	}
	return changed || readChanged, urgent, nil
}

func (a *publicAgent) uploadHostDiagnostics(state *hostDiagnosticState, device, name string) error {
	if len(state.Events) == 0 {
		return nil
	}
	n := min(60, len(state.Events))
	body, err := json.Marshal(struct {
		Source     string                `json:"source"`
		Device     string                `json:"device"`
		DeviceName string                `json:"device_name"`
		Session    string                `json:"session"`
		Events     []hostDiagnosticEvent `json:"events"`
	}{"windows-host", device, name, state.Session, state.Events[:n]})
	if err != nil {
		return err
	}
	code, response, err := a.remote.request("POST", "/v1/diag-log", a.current().HostToken, string(body))
	if err != nil {
		return err
	}
	if code != 200 {
		return fmt.Errorf("host diagnostic upload HTTP %d", code)
	}
	var ack struct {
		AcceptedThrough uint64 `json:"acceptedThrough"`
	}
	if err = json.Unmarshal([]byte(response), &ack); err != nil {
		return err
	}
	if ack.AcceptedThrough < state.Events[n-1].Seq {
		return errors.New("host diagnostic upload incomplete acknowledgement")
	}
	state.Events = state.Events[n:]
	return nil
}

func (a *publicAgent) runHostDiagnostics(ctx context.Context, directory, identityDirectory string) error {
	device, err := diagnosticDeviceID(identityDirectory)
	if err != nil {
		return err
	}
	spool := filepath.Join(directory, "host-telemetry.json")
	state, err := loadHostDiagnosticState(spool)
	if err != nil {
		return err
	}
	endpointHash := sha256.Sum256([]byte(a.remote.config.Server + "\n" + a.remote.config.Pin))
	serverID := hex.EncodeToString(endpointHash[:])
	if state.Server != "" && state.Server != serverID {
		return errors.New("host diagnostic spool belongs to another server")
	}
	state.Server = serverID
	backlog, err := hostDiagnosticBacklog(filepath.Dir(directory), directory, serverID)
	if err != nil {
		return err
	}
	state.add("HOST_DIAG_START version="+version, time.Now())
	if err = state.save(spool); err != nil {
		return err
	}
	ticker := time.NewTicker(time.Second)
	defer ticker.Stop()
	var retryAt time.Time
	backoff := time.Second
	nextUpload := time.Now()
	for {
		stopping := false
		select {
		case <-ctx.Done():
			stopping = true
		case <-ticker.C:
		}
		now := time.Now()
		changed, urgent, err := state.read(filepath.Join(directory, "rdpplus-host.exe.log"), now)
		if err != nil {
			return err
		}
		if changed {
			if err = state.save(spool); err != nil {
				return err
			}
		}
		if len(state.Events) > 0 && !now.Before(retryAt) && (urgent || stopping || !now.Before(nextUpload)) {
			if err = a.uploadHostDiagnostics(&state, device, diagnosticDeviceName()); err != nil {
				log.Printf("HOST_DIAG upload_failed error=%v pending=%d retry_ms=%d", err, len(state.Events), backoff.Milliseconds())
				retryAt = now.Add(backoff)
				backoff = min(30*time.Second, backoff*2)
			} else {
				backoff = time.Second
				retryAt = time.Time{}
				nextUpload = now.Add(5 * time.Second)
				if len(state.Events) > 0 {
					nextUpload = now
				}
				if err = state.save(spool); err != nil {
					return err
				}
			}
		}
		if stopping {
			return nil
		}
		// One older batch per tick allows interrupted app sessions to finish
		// uploading while current samples retain priority. The current host room
		// authorizes the upload, without persisting the former room credential.
		if len(backlog) > 0 && !now.Before(retryAt) {
			oldPath := backlog[0]
			old, err := loadHostDiagnosticState(oldPath)
			if err != nil {
				log.Printf("HOST_DIAG backlog_read_failed path=%q error=%v", oldPath, err)
				backlog = backlog[1:]
				continue
			}
			if len(old.Events) == 0 {
				backlog = backlog[1:]
			} else if err := a.uploadHostDiagnostics(&old, device, diagnosticDeviceName()); err != nil {
				log.Printf("HOST_DIAG backlog_upload_failed error=%v pending=%d", err, len(old.Events))
				retryAt = now.Add(backoff)
				backoff = min(30*time.Second, backoff*2)
			} else if err := old.save(oldPath); err != nil {
				log.Printf("HOST_DIAG backlog_save_failed path=%q error=%v", oldPath, err)
				backlog = backlog[1:]
			}
		}
	}
}

func hostDiagnosticBacklog(parent, current, serverID string) ([]string, error) {
	entries, err := os.ReadDir(parent)
	if err != nil {
		return nil, err
	}
	var paths []string
	for _, entry := range entries {
		if !entry.IsDir() || !strings.HasPrefix(entry.Name(), "session-") {
			continue
		}
		directory := filepath.Join(parent, entry.Name())
		if directory == current {
			continue
		}
		path := filepath.Join(directory, "host-telemetry.json")
		if _, err := os.Stat(path); errors.Is(err, os.ErrNotExist) {
			continue
		} else if err != nil {
			log.Printf("HOST_DIAG backlog_stat_failed path=%q error=%v", path, err)
			continue
		}
		state, err := loadHostDiagnosticState(path)
		if err != nil {
			log.Printf("HOST_DIAG backlog_read_failed path=%q error=%v", path, err)
			continue
		}
		if state.Server != serverID {
			continue
		}
		// Recover the final log records written between the last polling tick and
		// an interrupted process exit. Use the file date for time-only records.
		logPath := filepath.Join(directory, "rdpplus-host.exe.log")
		if info, statErr := os.Stat(logPath); statErr == nil {
			for {
				changed, _, readErr := state.read(logPath, info.ModTime().In(time.Local))
				if readErr != nil {
					log.Printf("HOST_DIAG backlog_tail_failed path=%q error=%v", logPath, readErr)
					break
				}
				if !changed {
					break
				}
				if err = state.save(path); err != nil {
					log.Printf("HOST_DIAG backlog_save_failed path=%q error=%v", path, err)
					break
				}
			}
		} else if !errors.Is(statErr, os.ErrNotExist) {
			log.Printf("HOST_DIAG backlog_log_stat_failed path=%q error=%v", logPath, statErr)
		}
		if len(state.Events) > 0 {
			paths = append(paths, path)
		}
	}
	return paths, nil
}

package main

import (
	"bufio"
	"bytes"
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"time"
	"unicode"
	"unicode/utf8"
)

const (
	diagRequestMax      = 64 << 10
	diagSessionMax      = 96
	diagDeviceNameMax   = 80
	diagCursorMax       = 8192
	diagCursorFileMax   = 2 << 20
	diagDecompressedMax = 512 << 10
)

type diagEvent struct {
	Seq  uint64 `json:"seq"`
	At   string `json:"at"`
	Line string `json:"line"`
}
type diagUpload struct {
	Source     string          `json:"source"`
	Device     string          `json:"device"`
	DeviceName string          `json:"device_name"`
	Session    string          `json:"session"`
	Events     json.RawMessage `json:"events"`
	Lines      []string        `json:"lines"`
}
type diagRecord struct {
	At         time.Time `json:"at"`
	Received   time.Time `json:"received_at"`
	Source     string    `json:"source"`
	Device     string    `json:"device"`
	DeviceName string    `json:"device_name"`
	Session    string    `json:"session"`
	Seq        uint64    `json:"seq"`
	Line       string    `json:"line"`
	Stream     string    `json:"stream,omitempty"`
}
type diagCursor struct {
	Through  uint64    `json:"through"`
	Received time.Time `json:"received_at"`
}
type diagFilter struct{ Source, Device, Session string }

var errDiagCursorLimit = errors.New("diagnostic session limit reached")

func validDiagID(value string, max int, required bool) bool {
	if value == "" {
		return !required
	}
	if len(value) > max || !utf8.ValidString(value) {
		return false
	}
	for _, r := range value {
		if !(r >= 'a' && r <= 'z' || r >= 'A' && r <= 'Z' || r >= '0' && r <= '9' || r == '-' || r == '_' || r == '.') {
			return false
		}
	}
	return true
}
func validDiagName(value string) bool {
	if !utf8.ValidString(value) || utf8.RuneCountInString(value) > diagDeviceNameMax {
		return false
	}
	for _, r := range value {
		if unicode.IsControl(r) || r == 0x2028 || r == 0x2029 {
			return false
		}
	}
	return true
}
func diagStream(source, device, session string) string {
	hash := sha256.Sum256([]byte(source + "\x00" + device + "\x00" + session))
	return hex.EncodeToString(hash[:])
}
func (in diagUpload) records(now time.Time) ([]diagRecord, bool, error) {
	modern := len(in.Events) > 0
	if modern {
		if !validDiagID(in.Source, 32, true) || !validDiagID(in.Device, 48, true) || !validDiagID(in.Session, diagSessionMax, true) || !validDiagName(in.DeviceName) || in.Lines != nil {
			return nil, true, errors.New("invalid diagnostic metadata")
		}
		var events []diagEvent
		if bytes.Equal(bytes.TrimSpace(in.Events), []byte("null")) || json.Unmarshal(in.Events, &events) != nil || len(events) > viewerLogLines || len(events) == 0 {
			return nil, true, errors.New("invalid diagnostic events")
		}
		result := make([]diagRecord, 0, len(events))
		var previous uint64
		for _, event := range events {
			at, err := time.Parse(time.RFC3339Nano, event.At)
			clean := scrubViewerLine(event.Line)
			if err != nil || at.UTC().Year() < 0 || at.UTC().Year() > 9999 || event.Seq == 0 || event.Seq <= previous || !utf8.ValidString(event.Line) || utf8.RuneCountInString(event.Line) > viewerLogLineMax || strings.TrimSpace(clean) == "" {
				return nil, true, errors.New("invalid diagnostic event")
			}
			previous = event.Seq
			result = append(result, diagRecord{At: at.UTC(), Received: now.UTC(), Source: scrubViewerLine(in.Source), Device: scrubViewerLine(in.Device), DeviceName: scrubViewerLine(in.DeviceName), Session: scrubViewerLine(in.Session), Seq: event.Seq, Line: clean, Stream: diagStream(in.Source, in.Device, in.Session)})
		}
		return result, true, nil
	}
	// Keep the original uploader's tail and scrubbing semantics.
	lines := in.Lines
	if len(lines) > viewerLogLines {
		lines = lines[len(lines)-viewerLogLines:]
	}
	records := make([]diagRecord, 0, len(lines))
	for _, line := range lines {
		clean := scrubViewerLine(line)
		if clean != "" {
			records = append(records, diagRecord{At: now.UTC(), Received: now.UTC(), Source: safeDiagLabel(in.Source, 32), Device: safeDiagLabel(in.Device, 48), Line: clean})
		}
	}
	return records, false, nil
}
func readableDiagRecord(record diagRecord) string {
	return fmt.Sprintf("event_at=%s received_at=%s source=%q device=%q device_name=%q session=%q seq=%d %s", record.At.UTC().Format(time.RFC3339Nano), record.Received.UTC().Format(time.RFC3339Nano), record.Source, record.Device, record.DeviceName, record.Session, record.Seq, record.Line)
}

// Browser lines may start with "HH:MM:SS.mmm sN", native lines with elapsed
// milliseconds. The address scrubber can turn the clock into "x:x.mmm".
// Match the event name only, never a sample name in another event's details.
var routineSampleLine = regexp.MustCompile(`^(?:(?:\d+ms|(?:\d\d:\d\d:\d\d|x:x)\.\d{3})\s+)?(?:s\d+\s+)?(?:VIEWER_MEDIA_SAMPLE|VIEWER_SAMPLE|RDPT_SAMPLE)(?:\s|$)`)

func routineDiagnosticSample(line string) bool {
	return routineSampleLine.MatchString(strings.TrimSpace(line))
}

func (filter diagFilter) matches(record diagRecord) bool {
	return (filter.Source == "" || filter.Source == record.Source) && (filter.Device == "" || filter.Device == record.Device) && (filter.Session == "" || filter.Session == record.Session)
}
func (h *publicHub) diagLog(w http.ResponseWriter, r *http.Request) {
	token := ""
	if header := r.Header.Get("Authorization"); strings.HasPrefix(header, "Bearer ") {
		token = strings.TrimPrefix(header, "Bearer ")
	}
	admin := h.config.EnrollmentToken != "" && authorized(r, h.config.EnrollmentToken)
	switch r.Method {
	case http.MethodPost:
		if !admin && !(h.registry != nil && token != "" && h.registry.validLogin(token)) && !h.validDiagRoomToken(token) && !h.validDiagRoomToken(r.URL.Query().Get("token")) {
			log.Printf("DIAG_REJECT status=%d reason=%s", http.StatusUnauthorized, "unauthorized")
			http.Error(w, "Unauthorized", http.StatusUnauthorized)
			return
		}
		if h.stateDir == "" {
			http.Error(w, "Diagnostic log storage unavailable", http.StatusServiceUnavailable)
			return
		}
		encoding := strings.ToLower(strings.TrimSpace(r.Header.Get("Content-Encoding")))
		if encoding != "" && encoding != "identity" && encoding != "gzip" {
			log.Printf("DIAG_REJECT status=%d reason=%s", http.StatusUnsupportedMediaType, "content_encoding")
			http.Error(w, "Unsupported content encoding", http.StatusUnsupportedMediaType)
			return
		}
		var data []byte
		var err error
		if encoding == "gzip" {
			compressed, readErr := io.ReadAll(http.MaxBytesReader(w, r.Body, diagRequestMax))
			if readErr != nil {
				var tooLarge *http.MaxBytesError
				if errors.As(readErr, &tooLarge) {
					log.Printf("DIAG_REJECT status=%d reason=%s", http.StatusRequestEntityTooLarge, "compressed_too_large")
					http.Error(w, "Diagnostic log too large", http.StatusRequestEntityTooLarge)
				} else {
					log.Printf("DIAG_REJECT status=%d reason=%s", http.StatusBadRequest, "invalid_body")
					http.Error(w, "Invalid diagnostic log", http.StatusBadRequest)
				}
				return
			}
			gz, gzipErr := gzip.NewReader(bytes.NewReader(compressed))
			if gzipErr == nil {
				data, err = io.ReadAll(io.LimitReader(gz, diagDecompressedMax+1))
				if err == nil {
					err = gz.Close()
				}
			}
			if gzipErr != nil || err != nil {
				log.Printf("DIAG_REJECT status=%d reason=%s", http.StatusBadRequest, "invalid_gzip")
				http.Error(w, "Invalid diagnostic log", http.StatusBadRequest)
				return
			}
			if len(data) > diagDecompressedMax {
				log.Printf("DIAG_REJECT status=%d reason=%s", http.StatusRequestEntityTooLarge, "decompressed_too_large")
				http.Error(w, "Diagnostic log too large", http.StatusRequestEntityTooLarge)
				return
			}
		} else {
			data, err = io.ReadAll(http.MaxBytesReader(w, r.Body, diagRequestMax))
		}
		if err != nil {
			var tooLarge *http.MaxBytesError
			if errors.As(err, &tooLarge) {
				log.Printf("DIAG_REJECT status=%d reason=%s", http.StatusRequestEntityTooLarge, "body_too_large")
				http.Error(w, "Diagnostic log too large", http.StatusRequestEntityTooLarge)
			} else {
				log.Printf("DIAG_REJECT status=%d reason=%s", http.StatusBadRequest, "invalid_body")
				http.Error(w, "Invalid diagnostic log", http.StatusBadRequest)
			}
			return
		}
		var input diagUpload
		trimmed := bytes.TrimSpace(data)
		if len(trimmed) == 0 || trimmed[0] != '{' || !utf8.Valid(data) || json.Unmarshal(data, &input) != nil {
			log.Printf("DIAG_REJECT status=%d reason=%s", http.StatusBadRequest, "invalid_json")
			http.Error(w, "Invalid diagnostic log", http.StatusBadRequest)
			return
		}
		now := time.Now().UTC()
		records, modern, err := input.records(now)
		if err != nil {
			log.Printf("DIAG_REJECT status=%d reason=%s", http.StatusBadRequest, "invalid_payload")
			http.Error(w, "Invalid diagnostic log", http.StatusBadRequest)
			return
		}
		stream := ""
		if modern {
			stream = diagStream(input.Source, input.Device, input.Session)
		}
		through, err := h.appendDiagRecords(records, stream, now)
		if err != nil {
			if errors.Is(err, errDiagCursorLimit) {
				log.Printf("DIAG_REJECT status=%d reason=%s", http.StatusTooManyRequests, "cursor_limit")
				http.Error(w, "Diagnostic session limit reached", http.StatusTooManyRequests)
			} else {
				log.Printf("DIAG_STORAGE_ERROR %v", err)
				http.Error(w, "Diagnostic log write failed", http.StatusInternalServerError)
			}
			return
		}
		if !modern {
			w.WriteHeader(http.StatusNoContent)
			return
		}
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(map[string]uint64{"acceptedThrough": through})
	case http.MethodGet:
		if !admin {
			http.Error(w, "Unauthorized", http.StatusUnauthorized)
			return
		}
		if h.stateDir == "" {
			http.Error(w, "Diagnostic log storage unavailable", http.StatusServiceUnavailable)
			return
		}
		query := r.URL.Query()
		filter := diagFilter{Source: query.Get("source"), Device: query.Get("device"), Session: query.Get("session")}
		if !validDiagID(filter.Source, 32, false) || !validDiagID(filter.Device, 48, false) || !validDiagID(filter.Session, diagSessionMax, false) {
			http.Error(w, "Invalid diagnostic filter", http.StatusBadRequest)
			return
		}
		filter.Source = scrubViewerLine(filter.Source)
		filter.Device = scrubViewerLine(filter.Device)
		filter.Session = scrubViewerLine(filter.Session)
		count := 200
		if raw := query.Get("lines"); raw != "" {
			n, err := strconv.Atoi(raw)
			if err != nil {
				http.Error(w, "Invalid diagnostic line count", http.StatusBadRequest)
				return
			}
			count = n
		}
		body, err := readDiagLogFiltered(h.stateDir, count, time.Now().UTC(), filter)
		if err != nil {
			log.Printf("DIAG_STORAGE_ERROR %v", err)
			http.Error(w, "Diagnostic log read failed", http.StatusInternalServerError)
			return
		}
		w.Header().Set("Content-Type", "text/plain; charset=utf-8")
		_, _ = io.WriteString(w, body)
	default:
		w.Header().Set("Allow", "GET, POST")
		http.Error(w, "Method not allowed", http.StatusMethodNotAllowed)
	}
}

func diagLogNames(directory string, now time.Time) ([]string, error) {
	entries, err := os.ReadDir(directory)
	if os.IsNotExist(err) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	cutoff := now.UTC().AddDate(0, 0, 1-diagLogDays).Format("20060102")
	today := now.UTC().Format("20060102")
	var names []string
	for _, entry := range entries {
		name := entry.Name()
		if entry.IsDir() || !strings.HasPrefix(name, "diag-") || !strings.HasSuffix(name, ".log") {
			continue
		}
		date := strings.TrimSuffix(strings.TrimPrefix(name, "diag-"), ".log")
		if len(date) == 8 && date >= cutoff && date <= today {
			names = append(names, name)
		}
	}
	sort.Strings(names)
	return names, nil
}

func (h *publicHub) loadDiagCursors(now time.Time) error {
	if h.diagCursors != nil {
		return nil
	}
	directory := filepath.Join(h.stateDir, "diag-logs")
	cursors := map[string]diagCursor{}
	file, err := os.Open(filepath.Join(directory, "diag-cursors.json"))
	if err == nil {
		data, readErr := io.ReadAll(io.LimitReader(file, diagCursorFileMax+1))
		closeErr := file.Close()
		if readErr != nil {
			return readErr
		}
		if closeErr != nil {
			return closeErr
		}
		if len(data) > diagCursorFileMax || json.Unmarshal(data, &cursors) != nil || cursors == nil || len(cursors) > diagCursorMax {
			return errors.New("invalid diagnostic cursor state")
		}
		for key, cursor := range cursors {
			if raw, e := hex.DecodeString(key); e != nil || len(raw) != 32 || cursor.Through == 0 || cursor.Received.IsZero() {
				return errors.New("invalid diagnostic cursor entry")
			}
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	// Recover records appended before an interrupted cursor-state replacement.
	names, err := diagLogNames(directory, now)
	if err != nil {
		return err
	}
	for _, name := range names {
		path := filepath.Join(directory, name)
		file, err := os.Open(path)
		if err != nil {
			return err
		}
		reader := bufio.NewReaderSize(file, 16<<10)
		var complete int64
		partial := false
		for {
			row, e := reader.ReadBytes('\n')
			if e == io.EOF {
				partial = len(row) > 0
				break
			}
			if e != nil {
				_ = file.Close()
				return e
			}
			complete += int64(len(row))
			if len(row) > diagRequestMax {
				continue
			}
			var record diagRecord
			if json.Unmarshal(row, &record) == nil && record.Stream != "" && record.Seq > 0 {
				cursor := cursors[record.Stream]
				if record.Seq > cursor.Through {
					cursor.Through = record.Seq
				}
				if record.Received.After(cursor.Received) {
					cursor.Received = record.Received
				}
				cursors[record.Stream] = cursor
			}
		}
		if err := file.Close(); err != nil {
			return err
		}
		// An incomplete final row can result from a process or disk failure.
		if partial {
			if err := os.Truncate(path, complete); err != nil {
				return err
			}
		}
	}
	if len(cursors) > diagCursorMax {
		return errDiagCursorLimit
	}
	h.diagCursors = cursors
	return nil
}

func writeDiagAtomic(path string, data []byte) (result error) {
	file, err := os.OpenFile(path+".new", os.O_CREATE|os.O_TRUNC|os.O_WRONLY, 0600)
	if err != nil {
		return err
	}
	defer func() {
		if result != nil {
			if cleanup := os.Remove(path + ".new"); cleanup != nil && !os.IsNotExist(cleanup) {
				result = errors.Join(result, cleanup)
			}
		}
	}()
	n, err := file.Write(data)
	if err == nil && n != len(data) {
		err = io.ErrShortWrite
	}
	if err == nil {
		err = file.Sync()
	}
	if closeErr := file.Close(); err == nil {
		err = closeErr
	}
	if err != nil {
		return err
	}
	return replacePrivateFile(path+".new", path)
}

func (h *publicHub) appendDiagRecords(records []diagRecord, stream string, now time.Time) (uint64, error) {
	diagLogMu.Lock()
	defer diagLogMu.Unlock()
	if h.stateDir == "" {
		return 0, errors.New("diagnostic log directory unavailable")
	}
	if err := h.loadDiagCursors(now); err != nil {
		return 0, err
	}
	// Cursors survive size-based log compaction and share seven-day retention.
	cutoff := now.UTC().AddDate(0, 0, 1-diagLogDays)
	cutoff = time.Date(cutoff.Year(), cutoff.Month(), cutoff.Day(), 0, 0, 0, 0, time.UTC)
	for key, cursor := range h.diagCursors {
		if cursor.Received.Before(cutoff) {
			delete(h.diagCursors, key)
		}
	}
	cursor := h.diagCursors[stream]
	samples := diagnosticSamplesEnabled()
	var accepted []diagRecord
	for _, record := range records {
		if stream == "" || record.Seq > cursor.Through {
			if stream != "" {
				cursor.Through = record.Seq
				cursor.Received = now.UTC()
			}
			if samples || !routineDiagnosticSample(record.Line) {
				if accepted == nil {
					accepted = make([]diagRecord, 0, len(records))
				}
				accepted = append(accepted, record)
			}
		}
	}
	if stream != "" && cursor.Through > 0 {
		if _, ok := h.diagCursors[stream]; !ok && len(h.diagCursors) >= diagCursorMax {
			return 0, errDiagCursorLimit
		}
	}
	var data bytes.Buffer
	for _, record := range accepted {
		line, err := json.Marshal(record)
		if err != nil {
			return 0, err
		}
		data.Write(line)
		data.WriteByte('\n')
	}
	if data.Len() > 0 {
		if err := appendDiagDataLocked(h.stateDir, data.Bytes(), now); err != nil {
			h.diagCursors = nil
			return 0, err
		}
	}
	if diagnosticJournalEnabled() {
		for _, record := range accepted {
			log.Printf("DIAG_EVENT %s", readableDiagRecord(record))
		}
	}
	if stream != "" && cursor.Through > 0 {
		h.diagCursors[stream] = cursor
	}
	if stream != "" || len(h.diagCursors) > 0 {
		h.diagCursorDirty = true
		if h.diagCursorLastFlush.IsZero() || now.Sub(h.diagCursorLastFlush) >= 5*time.Second {
			if err := h.flushDiagCursorsLocked(now); err != nil {
				return 0, err
			}
		}
	}
	return cursor.Through, nil
}

func (h *publicHub) flushDiagCursors(now ...time.Time) error {
	diagLogMu.Lock()
	defer diagLogMu.Unlock()
	t := time.Now().UTC()
	if len(now) > 0 {
		t = now[0].UTC()
	}
	return h.flushDiagCursorsLocked(t)
}

func (h *publicHub) flushDiagCursorsLocked(now time.Time) error {
	if !h.diagCursorDirty || h.stateDir == "" {
		return nil
	}
	state, err := json.Marshal(h.diagCursors)
	if err != nil {
		return err
	}
	if len(state) > diagCursorFileMax {
		return errDiagCursorLimit
	}
	dir := filepath.Join(h.stateDir, "diag-logs")
	if err = os.MkdirAll(dir, 0755); err != nil {
		return err
	}
	if err = writeDiagAtomic(filepath.Join(dir, "diag-cursors.json"), state); err != nil {
		return err
	}
	h.diagCursorDirty = false
	h.diagCursorLastFlush = now
	return nil
}

func readDiagLogFiltered(dir string, maxLines int, now time.Time, filter diagFilter) (string, error) {
	diagLogMu.Lock()
	defer diagLogMu.Unlock()
	maxLines = max(1, min(1000, maxLines))
	directory := filepath.Join(dir, "diag-logs")
	names, err := diagLogNames(directory, now)
	if err != nil {
		return "", err
	}
	// Scan forward with a bounded ring. Reading each 16 MiB file into a full
	// byte slice made a diagnostic request briefly consume several file sizes.
	tail := make([]string, 0, maxLines)
	for _, name := range names {
		file, err := os.Open(filepath.Join(directory, name))
		if err != nil {
			return "", err
		}
		err = scanCommittedDiagRows(file, func(row []byte) error {
			if len(row) == 0 {
				return nil
			}
			var record diagRecord
			line := ""
			if json.Unmarshal(row, &record) == nil && !record.Received.IsZero() {
				if filter.matches(record) {
					line = readableDiagRecord(record)
				}
			} else {
				// Existing text logs remain readable, including source/device
				// filters.
				line = string(row)
				start := strings.Index(line, " [")
				end := strings.Index(line, "] ")
				if start >= 0 && end > start {
					labels := strings.SplitN(line[start+2:end], "/", 2)
					if len(labels) == 2 {
						record.Source = labels[0]
						record.Device = labels[1]
					}
				}
				if !filter.matches(record) {
					line = ""
				}
			}
			if line != "" {
				if len(tail) == maxLines {
					copy(tail, tail[1:])
					tail[len(tail)-1] = line
				} else {
					tail = append(tail, line)
				}
			}
			return nil
		})
		closeErr := file.Close()
		if err != nil {
			return "", err
		}
		if closeErr != nil {
			return "", closeErr
		}
	}
	if len(tail) == 0 {
		return "", nil
	}
	return strings.Join(tail, "\n") + "\n", nil
}

// scanCommittedDiagRows invokes fn only for complete newline-terminated rows.
// Rows above the request limit are discarded in bounded chunks.
func scanCommittedDiagRows(file *os.File, fn func([]byte) error) error {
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
			// An unterminated final row is not committed.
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

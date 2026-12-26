package main

import (
	"bufio"
	"encoding/json"
	"errors"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"sync"
	"time"
	"unicode"
)

// The browser client keeps no logs of its own, so a stutter or failed connection
// could not be reconstructed afterwards. Lines are metadata only; the page never
// sends keys, text, cursor positions or addresses, and addresses are scrubbed again here.
const (
	viewerLogFileMax  = 2 << 20
	viewerLogTotalMax = 8 << 20
	viewerLogDays     = 7
	viewerLogLines    = 120
	viewerLogLineMax  = 400
)

var diagLogMu sync.Mutex

// Mirror state transitions and the compatible transport choice made before the
// first frame. Periodic samples require an explicit opt-in.
func diagnosticEvent(line string) bool {
	for _, field := range strings.Fields(line) {
		switch field {
		case "RDPT_ACTIVE", "RDPT_STOP", "RDPT_SUSPECT", "RDPT_RECOVERED", "RDPT_GIVE_UP",
			"RDPT_FALLBACK_BEGIN", "RDPT_FALLBACK_READY", "RDPT_FALLBACK_FRAME":
			return true
		}
		if strings.HasPrefix(field, "ANOMALY_") {
			return true
		}
	}
	return false
}

var (
	ipv4Pattern = regexp.MustCompile(`\b\d{1,3}(?:\.\d{1,3}){3}\b`)
	ipv6Pattern = regexp.MustCompile(`(?i)(?:[0-9a-f]{0,4}:){2,}[0-9a-f]{0,4}`)
)

const (
	diagLogFileMax  = 16 << 20
	diagLogTotalMax = 128 << 20
	diagLogDays     = 7
)

func safeDiagLabel(value string, max int) string {
	var b strings.Builder
	for _, r := range value {
		if unicode.IsLetter(r) || unicode.IsDigit(r) || r == '-' || r == '_' || r == '.' {
			b.WriteRune(r)
		}
	}
	clean := scrubViewerLine(b.String())
	runes := []rune(clean)
	if len(runes) > max {
		runes = runes[:max]
	}
	return string(runes)
}

// Reserve today's post-write size and sequence state before pruning. Capacity
// limits may remove the oldest complete rows before their seven-day expiry.
func pruneDiagLogs(directory, keep string, now time.Time, nextSize int64) error {
	entries, err := os.ReadDir(directory) // sorted by name, oldest date first
	if err != nil {
		return err
	}
	var older []os.FileInfo
	total := nextSize + diagCursorFileMax // reserve bounded sequence-state storage
	for _, entry := range entries {
		name := entry.Name()
		if entry.IsDir() || name == keep || !strings.HasPrefix(name, "diag-") || !strings.HasSuffix(name, ".log") {
			continue
		}
		info, err := entry.Info()
		if err != nil {
			return err
		}
		total += info.Size()
		older = append(older, info)
	}
	cutoff := "diag-" + now.AddDate(0, 0, 1-diagLogDays).Format("20060102") + ".log"
	for i, info := range older {
		if info.Name() >= cutoff && len(older)-i < diagLogDays && total <= diagLogTotalMax {
			break
		}
		if err := os.Remove(filepath.Join(directory, info.Name())); err != nil {
			return err
		}
		total -= info.Size()
	}
	return nil
}

func appendDiagLog(dir, source, device string, lines []string, now time.Time) error {
	h := &publicHub{stateDir: dir}
	input := diagUpload{Source: source, Device: device, Lines: lines}
	records, _, err := input.records(now)
	if err != nil {
		return err
	}
	_, err = h.appendDiagRecords(records, "", now)
	return err
}

func appendDiagDataLocked(dir string, data []byte, now time.Time) error {
	if dir == "" {
		return errors.New("日志目录不可用")
	}
	if len(data) > diagLogFileMax {
		return errors.New("diagnostic batch exceeds daily quota")
	}
	directory := filepath.Join(dir, "diag-logs")
	if err := os.MkdirAll(directory, 0755); err != nil {
		return err
	}
	file := "diag-" + now.UTC().Format("20060102") + ".log"
	path := filepath.Join(directory, file)
	info, err := os.Stat(path)
	if err != nil && !os.IsNotExist(err) {
		return err
	}
	var oldSize int64
	if info != nil {
		oldSize = info.Size()
	}
	nextSize := oldSize + int64(len(data))
	if nextSize > diagLogFileMax {
		keep := min(3*diagLogFileMax/4, diagLogFileMax-len(data))
		if err := pruneDiagLogs(directory, file, now.UTC(), int64(keep+len(data))); err != nil {
			return err
		}
		return compactDiagLog(path, data, keep)
	}
	if err := pruneDiagLogs(directory, file, now.UTC(), nextSize); err != nil {
		return err
	}
	f, err := os.OpenFile(path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0600)
	if err != nil {
		return err
	}
	n, err := f.Write(data)
	if err == nil && n != len(data) {
		err = io.ErrShortWrite
	}
	if err == nil {
		err = f.Sync()
	}
	if closeErr := f.Close(); err == nil {
		err = closeErr
	}
	if err != nil {
		// Remove a partial batch before it can be retried. A failed rollback is
		// returned as well and the next request rebuilds state from complete rows.
		if rollback := os.Truncate(path, oldSize); rollback != nil {
			return errors.Join(err, rollback)
		}
		return err
	}
	return nil
}

// compactDiagLog copies only the bounded tail of the old file. The previous
// implementation materialized the whole 16 MiB file and a second combined
// buffer before replacing it.
func compactDiagLog(path string, data []byte, keep int) (result error) {
	old, err := os.Open(path)
	if err != nil {
		return err
	}
	defer old.Close()
	info, err := old.Stat()
	if err != nil {
		return err
	}
	cut := info.Size() - int64(keep)
	if cut < 0 {
		cut = 0
	}
	if _, err = old.Seek(cut, io.SeekStart); err != nil {
		return err
	}
	tmp, err := os.OpenFile(path+".new", os.O_CREATE|os.O_TRUNC|os.O_WRONLY, 0600)
	if err != nil {
		return err
	}
	defer func() {
		if result != nil {
			_ = os.Remove(path + ".new")
		}
	}()
	reader := bufio.NewReaderSize(old, 32<<10)
	copyTail := true
	if cut > 0 {
		for {
			b, readErr := reader.ReadByte()
			if readErr != nil {
				if readErr == io.EOF {
					copyTail = false
					break
				}
				_ = tmp.Close()
				return readErr
			}
			if b == '\n' {
				break
			}
		}
	}
	if copyTail {
		_, err = io.Copy(tmp, reader)
	}
	if err != nil {
		_ = tmp.Close()
		return err
	}
	if _, err = tmp.Write(data); err != nil {
		_ = tmp.Close()
		return err
	}
	if err = tmp.Sync(); err != nil {
		_ = tmp.Close()
		return err
	}
	if err = tmp.Close(); err != nil {
		return err
	}
	if err = old.Close(); err != nil {
		return err
	}
	return replacePrivateFile(path+".new", path)
}

func readDiagLogTail(dir string, maxLines int, now time.Time) (string, error) {
	return readDiagLogFiltered(dir, maxLines, now, diagFilter{})
}

func scrubViewerLine(line string) string {
	var b strings.Builder
	for _, r := range line {
		if unicode.IsPrint(r) {
			b.WriteRune(r)
		}
	}
	runes := []rune(b.String())
	if len(runes) > viewerLogLineMax {
		runes = runes[:viewerLogLineMax]
	}
	out := ipv4Pattern.ReplaceAllString(string(runes), "x.x.x.x")
	return ipv6Pattern.ReplaceAllString(out, "x:x")
}

func pruneViewerLogs(directory, keep string) {
	entries, e := os.ReadDir(directory)
	if e != nil {
		return
	}
	names := []string{}
	for _, entry := range entries {
		if !entry.IsDir() && strings.HasPrefix(entry.Name(), "viewer-") && strings.HasSuffix(entry.Name(), ".log") {
			names = append(names, entry.Name())
		}
	}
	sort.Strings(names)
	var total int64
	sizes := map[string]int64{}
	for _, name := range names {
		if info, e := os.Stat(filepath.Join(directory, name)); e == nil {
			sizes[name] = info.Size()
			total += info.Size()
		}
	}
	for len(names) > 0 && names[0] != keep && (len(names) > viewerLogDays || total > viewerLogTotalMax) {
		if os.Remove(filepath.Join(directory, names[0])) == nil {
			total -= sizes[names[0]]
		}
		names = names[1:]
	}
}

// appendViewerLog adds already-timestamped lines to today's file under <dir>/viewer-logs.
func appendViewerLog(dir string, lines []string, now time.Time) error {
	if dir == "" {
		return errors.New("日志目录不可用")
	}
	if len(lines) > viewerLogLines {
		lines = lines[len(lines)-viewerLogLines:]
	}
	samples := diagnosticSamplesEnabled()
	var b strings.Builder
	for _, line := range lines {
		if !samples && routineDiagnosticSample(line) {
			continue
		}
		line = scrubViewerLine(line)
		if line == "" {
			continue
		}
		if len(line) < 12 || line[2] != ':' || line[5] != ':' || line[8] != '.' {
			line = now.Format("15:04:05.000") + " " + line
		}
		b.WriteString(line + "\n")
	}
	if b.Len() == 0 {
		return nil
	}
	directory := filepath.Join(dir, "viewer-logs")
	if e := os.MkdirAll(directory, 0700); e != nil {
		return e
	}
	if e := protectDirectory(directory); e != nil {
		return e
	}
	file := "viewer-" + now.Format("20060102") + ".log"
	path := filepath.Join(directory, file)
	created := false
	if info, e := os.Stat(path); e == nil && info.Size() >= viewerLogFileMax {
		return nil
	} else if e != nil {
		created = true
	}
	f, e := os.OpenFile(path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0600)
	if e != nil {
		return e
	}
	_, e = f.WriteString(b.String())
	if c := f.Close(); e == nil {
		e = c
	}
	if created {
		pruneViewerLogs(directory, file)
	}
	return e
}

type viewerRecent struct {
	Device string `json:"device"`
	Name   string `json:"name"`
	At     int64  `json:"at"`
}
type viewerPrefs struct {
	Quality string         `json:"quality"`
	Network string         `json:"network"`
	Recent  []viewerRecent `json:"recent,omitempty"`
}

var (
	qualityCatalog = loadQualityCatalog()
	qualityChoices = catalogQualityChoices()
	networkChoices = map[string]bool{"auto": true, "fixed": true, "cellular": true}
)

type qualityTierCatalog struct {
	Default string `json:"default"`
	Tiers   []struct {
		Value string `json:"value"`
		Label string `json:"label"`
	} `json:"tiers"`
	// Retired tier -> current tier, so a stored preference survives a catalog change.
	Legacy map[string]string `json:"legacy"`
}

func loadQualityCatalog() qualityTierCatalog {
	b, err := desktopFiles.ReadFile("desktop/quality-tiers.json")
	if err != nil {
		panic(err)
	}
	var catalog qualityTierCatalog
	if err = json.Unmarshal(b, &catalog); err != nil {
		panic(err)
	}
	return catalog
}

func catalogQualityChoices() map[string]bool {
	choices := map[string]bool{}
	for _, tier := range qualityCatalog.Tiers {
		if tier.Value == "" || tier.Label == "" || choices[tier.Value] {
			panic("invalid quality catalog")
		}
		choices[tier.Value] = true
	}
	if !choices[qualityCatalog.Default] {
		panic("missing default quality tier")
	}
	for old, current := range qualityCatalog.Legacy {
		if choices[old] || !choices[current] {
			panic("invalid legacy quality tier " + old)
		}
	}
	return choices
}

func readViewerPrefs(dir string) viewerPrefs {
	p := viewerPrefs{Quality: qualityCatalog.Default, Network: "auto"}
	var stored viewerPrefs
	if b, e := os.ReadFile(filepath.Join(dir, "prefs.json")); e == nil && json.Unmarshal(b, &stored) == nil {
		if qualityChoices[stored.Quality] {
			p.Quality = stored.Quality
		} else if current, ok := qualityCatalog.Legacy[stored.Quality]; ok {
			p.Quality = current
		}
		if networkChoices[stored.Network] {
			p.Network = stored.Network
		}
		for _, recent := range stored.Recent {
			if entry := cleanRecent(recent); entry != nil {
				entry.At = recent.At
				p.Recent = append(p.Recent, *entry)
			}
			if len(p.Recent) == 3 {
				break
			}
		}
	}
	return p
}

// cleanRecent keeps only the presentation fields the page needs. The server
// assigns the timestamp; codes and tokens never enter this list.
func cleanRecent(recent viewerRecent) *viewerRecent {
	device := strings.TrimSpace(recent.Device)
	if len(device) != 9 {
		return nil
	}
	for _, c := range device {
		if c < '0' || c > '9' {
			return nil
		}
	}
	name := strings.TrimSpace(recent.Name)
	if name == "" {
		name = "未命名设备"
	}
	if len([]rune(name)) > 40 {
		name = string([]rune(name)[:40])
	}
	return &viewerRecent{Device: device, Name: name}
}

// The page origin changes with every launch (random local port), so browser storage
// would forget these; the bridge keeps them next to the profile.
func updateViewerPrefs(dir, quality, network string, recent *viewerRecent) (viewerPrefs, error) {
	p := readViewerPrefs(dir)
	changed := false
	if quality != "" {
		if !qualityChoices[quality] {
			return p, errors.New("画质选项无效")
		}
		if p.Quality != quality {
			p.Quality = quality
			changed = true
		}
	}
	if network != "" {
		if !networkChoices[network] {
			return p, errors.New("网络选项无效")
		}
		if p.Network != network {
			p.Network = network
			changed = true
		}
	}
	if recent != nil {
		if entry := cleanRecent(*recent); entry != nil {
			entry.At = time.Now().Unix()
			next := []viewerRecent{*entry}
			for _, old := range p.Recent {
				if old.Device != entry.Device && len(next) < 3 {
					next = append(next, old)
				}
			}
			p.Recent = next
			changed = true
		}
	}
	if !changed {
		return p, nil
	}
	b, _ := json.Marshal(p)
	path := filepath.Join(dir, "prefs.json")
	if e := os.WriteFile(path+".new", b, 0600); e != nil {
		return p, e
	}
	return p, replacePrivateFile(path+".new", path)
}

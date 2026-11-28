package main

import (
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"time"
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

var (
	ipv4Pattern = regexp.MustCompile(`\b\d{1,3}(?:\.\d{1,3}){3}\b`)
	ipv6Pattern = regexp.MustCompile(`(?i)\b(?:[0-9a-f]{0,4}:){3,}[0-9a-f]{0,4}\b`)
)

func scrubViewerLine(line string) string {
	var b strings.Builder
	for _, r := range line {
		if r >= ' ' && r != 0x7f {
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
	var b strings.Builder
	for _, line := range lines {
		line = scrubViewerLine(line)
		if line == "" {
			continue
		}
		if len(line) < 12 || line[2] != ':' || line[5] != ':' || line[8] != '.' {
			line = now.Format("15:04:05.000") + " " + line
		}
		b.WriteString(line + "\n")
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
	Quality string `json:"quality"`
	Network string `json:"network"`
	// Rdpt: "auto" (RDPT video when the host offers it) or "off" (WebRTC video only).
	Rdpt   string         `json:"rdpt"`
	Recent []viewerRecent `json:"recent,omitempty"`
}

var (
	qualityCatalog = loadQualityCatalog()
	qualityChoices = catalogQualityChoices()
	networkChoices = map[string]bool{"auto": true, "fixed": true, "cellular": true}
	rdptChoices    = map[string]bool{"auto": true, "off": true}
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
	p := viewerPrefs{Quality: qualityCatalog.Default, Network: "auto", Rdpt: "auto"}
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
		if rdptChoices[stored.Rdpt] {
			p.Rdpt = stored.Rdpt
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
func updateViewerPrefs(dir, quality, network, rdpt string, recent *viewerRecent) (viewerPrefs, error) {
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
	if rdpt != "" {
		if !rdptChoices[rdpt] {
			return p, errors.New("抗丢包传输选项无效")
		}
		if p.Rdpt != rdpt {
			p.Rdpt = rdpt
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

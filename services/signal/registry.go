package main

import (
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"golang.org/x/crypto/bcrypt"
	"math/big"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"time"
)

type accountRecord struct {
	Salt     string
	Password []byte
}
type loginRecord struct {
	User    string
	Expires int64
}
type deviceRecord struct {
	ID, Name, Owner, Secret string
	Revision                int64
	LastSeen                int64
}
type devicePresence struct {
	Box, GuestBox, Salt, Proof, Room string
	Until, CodeUntil                 int64
	Used                             bool
}
type grantRecord struct {
	ID, Device, Label, Secret, Key string
	Expires                        int64
	Kind                           string
	LastConnected                  int64
}
type registryDisk struct {
	Accounts map[string]accountRecord
	Logins   map[string]loginRecord
	Devices  map[string]*deviceRecord
	Grants   map[string]*grantRecord
}
type attemptWindow struct {
	At    time.Time
	Count int
}
type registry struct {
	mu         sync.Mutex
	disk       registryDisk
	online     map[string]*devicePresence
	grantBoxes map[string]string
	limits     map[string]attemptWindow
	path       string
}
type registryRequest struct {
	Action      string            `json:"action"`
	Username    string            `json:"username"`
	Password    string            `json:"password"`
	Salt        string            `json:"salt"`
	Device      string            `json:"device"`
	DeviceToken string            `json:"deviceToken"`
	Name        string            `json:"name"`
	Kind        string            `json:"kind"`
	Box         string            `json:"box"`
	GuestBox    string            `json:"guestBox"`
	Proof       string            `json:"proof"`
	Code        string            `json:"code"`
	CodeUntil   int64             `json:"codeUntil"`
	Revision    int64             `json:"revision"`
	Room        string            `json:"room"`
	Grant       string            `json:"grant"`
	GrantToken  string            `json:"grantToken"`
	Remember    bool              `json:"remember"`
	GrantBoxes  map[string]string `json:"grantBoxes"`
	Recent      *viewerRecent     `json:"recent,omitempty"`
}

func loadRegistry(path string) (*registry, error) {
	r := &registry{path: path, online: map[string]*devicePresence{}, grantBoxes: map[string]string{}, limits: map[string]attemptWindow{}, disk: registryDisk{Accounts: map[string]accountRecord{}, Logins: map[string]loginRecord{}, Devices: map[string]*deviceRecord{}, Grants: map[string]*grantRecord{}}}
	b, e := os.ReadFile(path)
	if e != nil && !os.IsNotExist(e) {
		return nil, e
	}
	if e == nil {
		if e = json.Unmarshal(b, &r.disk); e != nil {
			return nil, e
		}
	}
	if r.disk.Accounts == nil || r.disk.Logins == nil || r.disk.Devices == nil || r.disk.Grants == nil {
		return nil, errors.New("invalid account store")
	}
	return r, nil
}
func (r *registry) save() error {
	if r.path == "" {
		return nil
	}
	b, e := json.Marshal(r.disk)
	if e != nil {
		return e
	}
	temp := r.path + ".new"
	if e = os.WriteFile(temp, b, 0600); e != nil {
		return e
	}
	return replacePrivateFile(temp, r.path)
}
func tokenHash(s string) string { h := sha256.Sum256([]byte(s)); return hex.EncodeToString(h[:]) }
func equalSecret(a, b string) bool {
	return len(a) == len(b) && subtle.ConstantTimeCompare([]byte(a), []byte(b)) == 1
}
func (r *registry) user(token string) string {
	v := r.disk.Logins[tokenHash(token)]
	if v.Expires > time.Now().Unix() {
		return v.User
	}
	return ""
}
func (r *registry) validLogin(token string) bool {
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.user(token) != ""
}
func (r *registry) limited(key string, max int) bool {
	now := time.Now()
	a := r.limits[key]
	if now.Sub(a.At) > time.Minute {
		a = attemptWindow{At: now}
	}
	a.Count++
	r.limits[key] = a
	if len(r.limits) > 10000 {
		for k, v := range r.limits {
			if now.Sub(v.At) > time.Minute {
				delete(r.limits, k)
			}
		}
	}
	return a.Count > max
}

var usernamePattern = regexp.MustCompile(`^[a-z0-9_.-]{3,40}$`)
var codePattern = regexp.MustCompile(`^[0-9]{6}$`)

func digits(n int) string {
	max := new(big.Int).Exp(big.NewInt(10), big.NewInt(int64(n)), nil)
	v, e := rand.Int(rand.Reader, max)
	if e != nil {
		panic(e)
	}
	return fmt.Sprintf("%0*d", n, v)
}
func (r *registry) handler(h *publicHub) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, q *http.Request) {
		if q.Method != "POST" || q.URL.Path != "/v2/action" {
			http.NotFound(w, q)
			return
		}
		var in registryRequest
		if e := json.NewDecoder(http.MaxBytesReader(w, q.Body, 65536)).Decode(&in); e != nil {
			http.Error(w, "请求格式不正确", 400)
			return
		}
		token := strings.TrimPrefix(q.Header.Get("Authorization"), "Bearer ")
		ip, _, _ := net.SplitHostPort(q.RemoteAddr)
		r.mu.Lock()
		defer r.mu.Unlock()
		w.Header().Set("Cache-Control", "no-store")
		// Roll back durable mutations if the atomic file replacement fails.
		var before registryDisk
		switch in.Action {
		case "register", "login", "logout", "bind", "resolve", "grant-connect", "revoke", "revoke-all", "grant-revoke", "delete-device", "rename-device":
			b, _ := json.Marshal(r.disk)
			json.Unmarshal(b, &before)
		}
		fail := func(code int, text string) { http.Error(w, text, code) }
		reply := func(v any) { w.Header().Set("Content-Type", "application/json"); json.NewEncoder(w).Encode(v) }
		persist := func() bool {
			if e := r.save(); e != nil {
				if before.Accounts != nil {
					r.disk = before
				}
				fail(500, "保存失败，请重试")
				return false
			}
			return true
		}
		user := r.user(token)
		now := time.Now().Unix()
		switch in.Action {
		case "grant-capabilities":
			reply(map[string]bool{"holderRevoke": true})
		case "salt":
			if r.limited("salt:"+ip, 30) {
				fail(429, "请稍后重试")
				return
			}
			a, ok := r.disk.Accounts[strings.ToLower(in.Username)]
			if !ok {
				a.Salt = tokenHash("rdpplus-unknown-" + strings.ToLower(in.Username))
			}
			reply(map[string]string{"salt": a.Salt})
		case "register", "login":
			if r.limited("auth:"+ip, 10) {
				fail(429, "尝试过于频繁，请稍后重试")
				return
			}
			name := strings.ToLower(strings.TrimSpace(in.Username))
			if !usernamePattern.MatchString(name) || len(in.Password) != 64 {
				fail(400, "账号或密码格式不正确")
				return
			}
			a, exists := r.disk.Accounts[name]
			if in.Action == "register" {
				if exists {
					fail(409, "账号已存在")
					return
				}
				if len(r.disk.Accounts) >= 1000 || len(in.Salt) != 64 {
					fail(400, "无法注册")
					return
				}
				hash, e := bcrypt.GenerateFromPassword([]byte(in.Password), 12)
				if e != nil {
					fail(500, "注册失败")
					return
				}
				a = accountRecord{Salt: in.Salt, Password: hash}
				r.disk.Accounts[name] = a
			} else if !exists || bcrypt.CompareHashAndPassword(a.Password, []byte(in.Password)) != nil {
				fail(401, "账号或密码不正确")
				return
			}
			for k, v := range r.disk.Logins {
				if v.Expires < now {
					delete(r.disk.Logins, k)
				}
			}
			session := secret()
			r.disk.Logins[tokenHash(session)] = loginRecord{User: name, Expires: now + 30*86400}
			if persist() {
				reply(map[string]string{"token": session, "username": name})
			}
		case "logout":
			delete(r.disk.Logins, tokenHash(token))
			if persist() {
				reply(map[string]bool{"ok": true})
			}
		case "bind":
			if user == "" && (h.config.EnrollmentToken == "" || !equalSecret(token, h.config.EnrollmentToken)) {
				fail(401, "请登录或配置服务器")
				return
			}
			if len(in.Name) < 1 || len(in.Name) > 80 {
				fail(400, "设备名称不正确")
				return
			}
			if in.Device != "" {
				d := r.disk.Devices[in.Device]
				if d == nil || !equalSecret(d.Secret, tokenHash(in.DeviceToken)) {
					fail(403, "设备身份无效")
					return
				}
				if d.Owner != "" && d.Owner != user {
					fail(403, "设备已绑定其他账号")
					return
				}
				d.Owner = user
				d.Name = in.Name
				if persist() {
					reply(map[string]any{"device": d.ID, "deviceToken": in.DeviceToken, "revision": d.Revision})
				}
				return
			}
			if len(r.disk.Devices) >= 5000 {
				fail(429, "设备数量已达上限")
				return
			}
			id := digits(9)
			for r.disk.Devices[id] != nil {
				id = digits(9)
			}
			key := secret()
			r.disk.Devices[id] = &deviceRecord{ID: id, Name: in.Name, Owner: user, Secret: tokenHash(key)}
			if persist() {
				reply(map[string]any{"device": id, "deviceToken": key, "revision": 0})
			}
		case "publish", "device-state":
			d := r.disk.Devices[in.Device]
			if d == nil || !equalSecret(d.Secret, tokenHash(token)) {
				fail(403, "设备授权已失效")
				return
			}
			if in.Action == "publish" {
				if in.Revision != d.Revision {
					fail(409, "授权已变更，请重新共享")
					return
				}
				if len(in.Box) > 8192 || len(in.GuestBox) > 8192 || len(in.Room) != 43 || len(in.Salt) != 64 || len(in.Proof) != 64 {
					fail(400, "设备状态不正确")
					return
				}
				if h.lookup(in.Room) == nil {
					fail(409, "共享会话已失效")
					return
				}
				used := false
				// Client wall clocks may be ahead or behind. The server owns the
				// ten-minute lifetime; publishing the same proof must never renew it.
				codeUntil := now + 600
				if old := r.online[d.ID]; old == nil || old.Room != in.Room {
					for id, g := range r.disk.Grants {
						if g.Device == d.ID {
							delete(r.grantBoxes, id)
						}
					}
				}
				if old := r.online[d.ID]; old != nil && old.Proof == in.Proof && old.Salt == in.Salt {
					used = old.Used
					codeUntil = old.CodeUntil
				}
				r.online[d.ID] = &devicePresence{Box: in.Box, GuestBox: in.GuestBox, Salt: in.Salt, Proof: in.Proof, Room: in.Room, Until: now + 30, CodeUntil: codeUntil, Used: used}
				// Last online is presentation-only and persists additively. Write at
				// most every five minutes so heartbeats do not rewrite the store.
				previousSeen := d.LastSeen
				d.LastSeen = now
				if previousSeen == 0 || now-previousSeen > 300 {
					_ = r.save()
				}
				for id, box := range in.GrantBoxes {
					if g := r.disk.Grants[id]; g != nil && g.Device == d.ID && len(box) <= 8192 {
						r.grantBoxes[id] = box
					}
				}
			}
			grants := []map[string]string{}
			for _, g := range r.disk.Grants {
				if g.Device == d.ID && g.Expires > now {
					grants = append(grants, map[string]string{"id": g.ID, "key": g.Key})
				}
			}
			used := false
			if p := r.online[d.ID]; p != nil {
				used = p.Used
			}
			reply(map[string]any{"revision": d.Revision, "grants": grants, "used": used})
		case "devices":
			if user == "" {
				fail(401, "请重新登录")
				return
			}
			devices := []map[string]any{}
			for _, d := range r.disk.Devices {
				if d.Owner == user {
					p := r.online[d.ID]
					online := p != nil && p.Until > now && h.lookup(p.Room) != nil
					box := ""
					if online {
						box = p.Box
					}
					devices = append(devices, map[string]any{"id": d.ID, "name": d.Name, "online": online, "box": box, "lastSeen": lastSeenOf(d, r.online[d.ID])})
				}
			}
			reply(map[string]any{"devices": devices})
		case "delete-device":
			if user == "" {
				fail(401, "请重新登录")
				return
			}
			d := r.disk.Devices[in.Device]
			if d == nil {
				fail(404, "设备不存在")
				return
			}
			if d.Owner != user {
				fail(403, "没有管理权限")
				return
			}
			for id, g := range r.disk.Grants {
				if g.Device == d.ID {
					delete(r.disk.Grants, id)
					delete(r.grantBoxes, id)
				}
			}
			delete(r.disk.Devices, d.ID)
			if !persist() {
				return
			}
			r.invalidateDevice(h, d.ID)
			reply(map[string]any{"ok": true, "deleted": d.ID})
		case "rename-device":
			if user == "" {
				fail(401, "请重新登录")
				return
			}
			name := strings.TrimSpace(in.Name)
			if len(name) < 1 || len(name) > 80 {
				fail(400, "设备名称不正确")
				return
			}
			d := r.disk.Devices[in.Device]
			if d == nil {
				fail(404, "设备不存在")
				return
			}
			if d.Owner != user {
				fail(403, "没有管理权限")
				return
			}
			d.Name = name
			if persist() {
				reply(map[string]any{"ok": true, "device": d.ID, "name": d.Name})
			}
		case "resolve":
			if r.limited("resolve-ip:"+ip, 20) || r.limited("resolve-device:"+in.Device, 5) {
				fail(429, "验证码尝试次数过多，请稍后重试")
				return
			}
			d := r.disk.Devices[in.Device]
			p := r.online[in.Device]
			if d == nil || p == nil || p.Until <= now || h.lookup(p.Room) == nil {
				fail(404, "设备当前不在线")
				return
			}
			if !codePattern.MatchString(in.Code) || p.Used || p.CodeUntil <= now || !equalSecret(p.Proof, tokenHash(p.Salt+in.Code)) {
				fail(401, "验证码不正确或已失效")
				return
			}
			out := map[string]any{"box": p.GuestBox, "salt": p.Salt, "name": d.Name}
			if in.Remember {
				count := 0
				for id, g := range r.disk.Grants {
					if g.Expires <= now {
						delete(r.disk.Grants, id)
						continue
					}
					if g.Device == d.ID {
						count++
					}
				}
				if count >= 32 {
					fail(429, "保存的授权过多，请先撤销旧授权")
					return
				}
				id, key, auth := secret(), secret(), secret()
				label := in.Name
				if len(label) > 80 {
					label = label[:80]
				}
				if label == "" {
					label = "已授权设备"
				}
				kind := in.Kind
				if kind != "android" && kind != "browser" && kind != "windows" {
					kind = "unknown"
				}
				r.disk.Grants[id] = &grantRecord{ID: id, Device: d.ID, Label: label, Secret: tokenHash(auth), Key: key, Expires: now + 90*86400, Kind: kind, LastConnected: now}
				out["grant"] = id
				out["grantToken"] = auth
				out["grantKey"] = key
				if !persist() {
					return
				}
			}
			p.Used = true
			reply(out)
		case "grant-status":
			g := r.disk.Grants[in.Grant]
			if g == nil || !equalSecret(g.Secret, tokenHash(in.GrantToken)) {
				fail(403, "授权已失效")
				return
			}
			d := r.disk.Devices[g.Device]
			if d == nil {
				fail(404, "设备不存在")
				return
			}
			p := r.online[g.Device]
			online := p != nil && p.Until > now && h.lookup(p.Room) != nil
			reply(map[string]any{"id": d.ID, "name": d.Name, "online": online, "expires": g.Expires, "lastConnected": g.LastConnected})
		case "grant-connect":
			g := r.disk.Grants[in.Grant]
			if g == nil || !equalSecret(g.Secret, tokenHash(in.GrantToken)) {
				fail(403, "授权已失效")
				return
			}
			if g.Expires <= now {
				fail(410, "授权已过期，请重新输入验证码连接")
				return
			}
			p := r.online[g.Device]
			if p == nil || p.Until <= now || h.lookup(p.Room) == nil {
				fail(404, "设备当前不在线")
				return
			}
			box := r.grantBoxes[g.ID]
			if box == "" {
				fail(409, "设备正在更新授权，请稍后重试")
				return
			}
			g.LastConnected = now
			if persist() {
				reply(map[string]string{"box": box, "name": r.disk.Devices[g.Device].Name})
			}
		case "grant-revoke":
			// The capability belongs to one saved authorization. A login, device ID,
			// or another authorization's token cannot revoke it.
			g := r.disk.Grants[in.Grant]
			if g == nil || !equalSecret(g.Secret, tokenHash(in.GrantToken)) {
				fail(403, "没有撤销这条授权的权限")
				return
			}
			d := r.disk.Devices[g.Device]
			delete(r.disk.Grants, g.ID)
			d.Revision++
			if !persist() {
				return
			}
			delete(r.grantBoxes, g.ID)
			r.invalidateDevice(h, d.ID)
			reply(map[string]bool{"ok": true})
		case "grants", "revoke", "revoke-all":
			d := r.disk.Devices[in.Device]
			if d == nil || !(user != "" && d.Owner == user || equalSecret(d.Secret, tokenHash(in.DeviceToken))) {
				fail(403, "没有管理权限")
				return
			}
			if in.Action == "grants" {
				items := []map[string]any{}
				for _, g := range r.disk.Grants {
					if g.Device == d.ID {
						items = append(items, map[string]any{"id": g.ID, "name": g.Label, "expires": g.Expires, "kind": g.Kind, "lastConnected": g.LastConnected})
					}
				}
				reply(map[string]any{"grants": items})
				return
			}
			g := r.disk.Grants[in.Grant]
			if in.Action == "revoke" && (g == nil || g.Device != d.ID) {
				fail(404, "授权不存在")
				return
			}
			removed := []string{}
			for id, grant := range r.disk.Grants {
				if grant.Device == d.ID && (in.Action == "revoke-all" || id == in.Grant) {
					delete(r.disk.Grants, id)
					removed = append(removed, id)
				}
			}
			d.Revision++
			if !persist() {
				return
			}
			for _, id := range removed {
				delete(r.grantBoxes, id)
			}
			r.invalidateDevice(h, d.ID)
			reply(map[string]bool{"ok": true})
		default:
			fail(404, "未知操作")
		}
	})
}

// Called under registry.mu, after durable revocation. The existing revision
// protocol makes the host rotate its room and drop the active session.
func (r *registry) invalidateDevice(h *publicHub, id string) {
	if p := r.online[id]; p != nil {
		h.mu.Lock()
		delete(h.rooms, p.Room)
		h.mu.Unlock()
		delete(r.online, id)
	}
}

func registryPath(config string) string { return filepath.Join(filepath.Dir(config), "accounts.json") }

// lastSeenOf returns the newest known online time. A live presence started at
// Until-30 seconds (the fixed 30-second lease), which may be newer than the
// throttled durable write.
func lastSeenOf(device *deviceRecord, presence *devicePresence) int64 {
	last := device.LastSeen
	if presence != nil && presence.Until-30 > last {
		last = presence.Until - 30
	}
	return last
}

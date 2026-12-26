package main

import (
	"bytes"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"math/big"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"time"

	"golang.org/x/crypto/bcrypt"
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
	GrantRevision           int64 `json:"grantRevision,omitempty"`
	LastSeen                int64
	HostCredentialHash      string `json:"hostCredentialHash,omitempty"`
	HostEnabled             bool   `json:"hostEnabled,omitempty"`
}

func (d *deviceRecord) rotateGrants() {
	d.GrantRevision++
	// Legacy publishers learn that they must rebind via Revision. An
	// enrolled host instead renews its revoked room with the same enrollment.
	if !d.HostEnabled {
		d.Revision++
	}
}

type devicePresence struct {
	instance                         *publicRoom
	Box, GuestBox, Salt, Proof, Room string
	Until, CodeUntil                 int64
	Used                             bool
}

// An expired room ID can be registered again. Presence and tickets must
// belong to the published instance, not a later use of its name.
func (p *devicePresence) liveRoom(h *publicHub, d *deviceRecord, now int64) *publicRoom {
	if p == nil || d == nil || p.Until <= now {
		return nil
	}
	room := h.lookup(p.Room)
	if room == nil || (p.instance != nil && p.instance != room) {
		return nil
	}
	if room.authVersion >= 2 {
		if !d.HostEnabled || room.device != d.ID || room.revision != d.Revision {
			return nil
		}
	} else if d.HostEnabled {
		return nil
	}
	return room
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
	grantBytes int
	limits     map[string]attemptWindow
	path       string
	admissions map[string]*admissionRecord
}

// Leave headroom under MemoryMax=256M for the registry, SDP, TURN and UDP
// buffers. Count actual retained ciphertext, including replacement deltas.
const maxGrantBoxBytes = 16 << 20

func (r *registry) dropGrantBoxLocked(id string) {
	r.grantBytes -= len(r.grantBoxes[id])
	delete(r.grantBoxes, id)
}

func (r *registry) sweepGrantBoxesLocked(now int64) {
	for id := range r.grantBoxes {
		g := r.disk.Grants[id]
		if g == nil || g.Expires <= now || r.online[g.Device] == nil || r.online[g.Device].Until <= now {
			r.dropGrantBoxLocked(id)
		}
	}
}

func (r *registry) publishBoxesLocked(device string, boxes map[string]string, rotate bool, now int64) bool {
	// Preflight the whole publication before replacing any working payload.
	total := r.grantBytes
	if rotate {
		for id := range r.grantBoxes {
			if g := r.disk.Grants[id]; g != nil && g.Device == device {
				total -= len(r.grantBoxes[id])
			}
		}
	}
	for id, box := range boxes {
		if g := r.disk.Grants[id]; g != nil && g.Device == device && g.Expires > now && len(box) <= 8192 {
			total += len(box)
			if !rotate {
				total -= len(r.grantBoxes[id])
			}
		} else {
			delete(boxes, id)
		}
	}
	if total > maxGrantBoxBytes {
		return false
	}
	if rotate {
		r.clearDeviceBoxesLocked(device)
	}
	for id, box := range boxes {
		r.grantBoxes[id] = box
	}
	r.grantBytes = total
	return true
}

func (r *registry) clearDeviceBoxesLocked(device string) {
	for id := range r.grantBoxes {
		if g := r.disk.Grants[id]; g != nil && g.Device == device {
			r.dropGrantBoxLocked(id)
		}
	}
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
	SessionID   string            `json:"sessionId,omitempty"`
	AuthVersion int               `json:"authVersion,omitempty"`
}

func loadRegistry(path string) (*registry, error) {
	r := &registry{path: path, online: map[string]*devicePresence{}, grantBoxes: map[string]string{}, limits: map[string]attemptWindow{}, admissions: map[string]*admissionRecord{}, disk: registryDisk{Accounts: map[string]accountRecord{}, Logins: map[string]loginRecord{}, Devices: map[string]*deviceRecord{}, Grants: map[string]*grantRecord{}}}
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

// Rate-limit and snapshot before bcrypt. The handler compares the snapshot
// again under the commit lock, before taking any rollback state.
func (r *registry) authenticate(in registryRequest, ip string) (string, accountRecord, int, string) {
	name := strings.ToLower(strings.TrimSpace(in.Username))
	r.mu.Lock()
	limited := r.limited("auth:"+ip, 10)
	a, exists := r.disk.Accounts[name]
	a.Password = bytes.Clone(a.Password)
	full := len(r.disk.Accounts) >= 1000
	r.mu.Unlock()
	if limited {
		return name, a, 429, "尝试过于频繁，请稍后重试"
	}
	if !usernamePattern.MatchString(name) || len(in.Password) != 64 {
		return name, a, 400, "账号或密码格式不正确"
	}
	if in.Action == "register" {
		if exists {
			return name, a, 409, "账号已存在"
		}
		if full || len(in.Salt) != 64 {
			return name, a, 400, "无法注册"
		}
		hash, err := bcrypt.GenerateFromPassword([]byte(in.Password), 12)
		if err != nil {
			return name, a, 500, "注册失败"
		}
		a = accountRecord{Salt: in.Salt, Password: hash}
	} else if !exists || bcrypt.CompareHashAndPassword(a.Password, []byte(in.Password)) != nil {
		return name, a, 401, "账号或密码不正确"
	}
	return name, a, 0, ""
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
		if r.handleUnattendedAction(h, w, q, in) {
			return
		}
		token, bearer := strings.CutPrefix(q.Header.Get("Authorization"), "Bearer ")
		if !bearer {
			token = ""
		}
		hostAuth := (in.Action == "publish" || in.Action == "device-state") && in.AuthVersion == 2 && r.verifyHostCredential(in.Device, token, in.Revision)
		ip, _, _ := net.SplitHostPort(q.RemoteAddr)
		w.Header().Set("Cache-Control", "no-store")
		var name string
		var account accountRecord
		if in.Action == "register" || in.Action == "login" {
			var status int
			var message string
			name, account, status, message = r.authenticate(in, ip)
			if status != 0 {
				http.Error(w, message, status)
				return
			}
		}

		// Only immutable values and newly built response objects leave this
		// critical section. No encoder or peer write holds the registry lock.
		var result any
		var issued string
		var status int
		var message string
		fail := func(code int, text string) { status, message = code, text }
		reply := func(v any) { result = v }
		r.mu.Lock()
		defer func() {
			if status != 0 && issued != "" {
				delete(r.admissions, tokenHash(issued))
			}
			r.mu.Unlock()
			if status != 0 {
				http.Error(w, message, status)
			} else if result != nil {
				writeRegistryJSON(w, result)
			}
		}()
		// Keep rollback local to the records being changed. Cloning the
		// entire store on every request can exceed the service memory limit.
		persist := func(rollback func()) bool {
			if e := r.save(); e != nil {
				rollback()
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
			current, exists := r.disk.Accounts[name]
			if in.Action == "register" {
				if exists {
					fail(409, "账号已存在")
					return
				}
				if len(r.disk.Accounts) >= 1000 {
					fail(400, "无法注册")
					return
				}
				r.disk.Accounts[name] = account
			} else if !exists || current.Salt != account.Salt || !bytes.Equal(current.Password, account.Password) {
				fail(401, "账号或密码不正确")
				return
			}
			expired := map[string]loginRecord{}
			for k, v := range r.disk.Logins {
				if v.Expires <= now {
					expired[k] = v
					delete(r.disk.Logins, k)
				}
			}
			session := secret()
			r.disk.Logins[tokenHash(session)] = loginRecord{User: name, Expires: now + 30*86400}
			if persist(func() {
				delete(r.disk.Logins, tokenHash(session))
				for k, v := range expired {
					r.disk.Logins[k] = v
				}
				if in.Action == "register" {
					delete(r.disk.Accounts, name)
				}
			}) {
				reply(map[string]string{"token": session, "username": name})
			}
		case "logout":
			id := tokenHash(token)
			login, exists := r.disk.Logins[id]
			delete(r.disk.Logins, id)
			if persist(func() {
				if exists {
					r.disk.Logins[id] = login
				}
			}) {
				r.sweepAdmissionsLocked(h, time.Now())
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
				before := *d
				d.Owner = user
				d.Name = in.Name
				if persist(func() { *d = before }) {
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
			if persist(func() { delete(r.disk.Devices, id) }) {
				reply(map[string]any{"device": id, "deviceToken": key, "revision": 0})
			}
		case "publish", "device-state":
			d := r.disk.Devices[in.Device]
			if d == nil || token == "" || (!equalSecret(d.Secret, tokenHash(token)) && !(hostAuth && r.hostRegistrationCurrentLocked(in.Device, in.Revision))) {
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
				room := h.lookup(in.Room)
				if room == nil {
					fail(409, "共享会话已失效")
					return
				}
				// Neither a legacy room nor another device's room may become
				// the published presence for a protected host.
				if room.authVersion >= 2 {
					if in.AuthVersion != 2 || room.device != d.ID || room.revision != d.Revision || !d.HostEnabled || in.Box == "" {
						fail(403, "无人值守授权不匹配")
						return
					}
				} else if d.HostEnabled || in.AuthVersion >= 2 {
					fail(403, "需要受保护的共享会话")
					return
				}
				used := false
				// Client wall clocks may be ahead or behind. The server owns the
				// ten-minute lifetime; publishing the same proof must never renew it.
				codeUntil := now + 600
				old := r.online[d.ID]
				rotate := old == nil || old.instance != room
				if !r.publishBoxesLocked(d.ID, in.GrantBoxes, rotate, now) {
					fail(http.StatusServiceUnavailable, "授权存储容量不足，请稍后重试")
					return
				}
				if rotate && old != nil {
					r.revokeAdmissionsLocked(d.ID)
					if old.instance != nil && old.instance.device == d.ID {
						h.mu.Lock()
						if h.rooms[old.Room] == old.instance {
							h.revokeRoomLocked(old.Room)
						}
						h.mu.Unlock()
					}
				}
				if old != nil && old.Proof == in.Proof && old.Salt == in.Salt {
					used = old.Used
					codeUntil = old.CodeUntil
				}
				r.online[d.ID] = &devicePresence{instance: room, Box: in.Box, GuestBox: in.GuestBox, Salt: in.Salt, Proof: in.Proof, Room: in.Room, Until: now + 30, CodeUntil: codeUntil, Used: used}
				// Last online is presentation-only and persists additively. Write at
				// most every five minutes so heartbeats do not rewrite the store.
				previousSeen := d.LastSeen
				d.LastSeen = now
				if previousSeen == 0 || now-previousSeen > 300 {
					_ = r.save()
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
					room := p.liveRoom(h, d, now)
					online := room != nil
					box := ""
					if online && room.authVersion < 2 && !d.HostEnabled {
						box = p.Box
					}
					devices = append(devices, map[string]any{"id": d.ID, "name": d.Name, "online": online, "box": box, "revision": d.Revision, "lastSeen": lastSeenOf(d, r.online[d.ID])})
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
			removed := map[string]*grantRecord{}
			for id, g := range r.disk.Grants {
				if g.Device == d.ID {
					removed[id] = g
					delete(r.disk.Grants, id)
				}
			}
			delete(r.disk.Devices, d.ID)
			if !persist(func() {
				r.disk.Devices[d.ID] = d
				for id, g := range removed {
					r.disk.Grants[id] = g
				}
			}) {
				return
			}
			for id := range removed {
				r.dropGrantBoxLocked(id)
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
			previous := d.Name
			d.Name = name
			if persist(func() { d.Name = previous }) {
				reply(map[string]any{"ok": true, "device": d.ID, "name": d.Name})
			}
		case "resolve":
			if r.limited("resolve-ip:"+ip, 20) || r.limited("resolve-device:"+in.Device, 5) {
				fail(429, "验证码尝试次数过多，请稍后重试")
				return
			}
			d := r.disk.Devices[in.Device]
			p := r.online[in.Device]
			room := p.liveRoom(h, d, now)
			if room == nil {
				fail(404, "设备当前不在线")
				return
			}
			if !codePattern.MatchString(in.Code) || p.Used || p.CodeUntil <= now || !equalSecret(p.Proof, tokenHash(p.Salt+in.Code)) {
				fail(401, "验证码不正确或已失效")
				return
			}
			out := map[string]any{"box": p.GuestBox, "salt": p.Salt, "name": d.Name, "revision": d.Revision}
			if room.authVersion >= 2 {
				ticket, expires, issueErr := r.issueAdmissionLocked(d.ID, p.Room, d.Revision, "guest", ip)
				if issueErr != nil {
					fail(500, "无法创建连接准入")
					return
				}
				issued = ticket
				out["accessTicket"], out["expiresAt"], out["ice"] = ticket, expires, h.iceConfigFor(p.Room, "client", true)
			}
			if in.Remember {
				count := 0
				expired := map[string]*grantRecord{}
				for id, g := range r.disk.Grants {
					if g.Expires <= now {
						expired[id] = g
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
				for k := range expired {
					delete(r.disk.Grants, k)
				}
				if !persist(func() {
					delete(r.disk.Grants, id)
					for k, g := range expired {
						r.disk.Grants[k] = g
					}
				}) {
					return
				}
				for k := range expired {
					r.dropGrantBoxLocked(k)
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
			online := p.liveRoom(h, d, now) != nil
			reply(map[string]any{"id": d.ID, "name": d.Name, "online": online, "expires": g.Expires, "lastConnected": g.LastConnected})
		case "grant-connect":
			g := r.disk.Grants[in.Grant]
			if g == nil || !equalSecret(g.Secret, tokenHash(in.GrantToken)) {
				fail(403, "授权已失效")
				return
			}
			if g.Expires <= now {
				r.dropGrantBoxLocked(g.ID)
				fail(410, "授权已过期，请重新输入验证码连接")
				return
			}
			d := r.disk.Devices[g.Device]
			if d == nil {
				fail(404, "设备不存在")
				return
			}
			p := r.online[g.Device]
			room := p.liveRoom(h, d, now)
			if room == nil {
				fail(404, "设备当前不在线")
				return
			}
			box := r.grantBoxes[g.ID]
			if box == "" {
				fail(409, "设备正在更新授权，请稍后重试")
				return
			}
			out := map[string]any{"box": box, "name": r.disk.Devices[g.Device].Name, "revision": d.Revision}
			if room.authVersion >= 2 {
				ticket, expires, issueErr := r.issueAdmissionLocked(d.ID, p.Room, d.Revision, "grant", g.ID)
				if issueErr != nil {
					fail(500, "无法创建连接准入")
					return
				}
				issued = ticket
				out["accessTicket"], out["expiresAt"], out["ice"] = ticket, expires, h.iceConfigFor(p.Room, "client", true)
			}
			previous := g.LastConnected
			g.LastConnected = now
			if persist(func() { g.LastConnected = previous }) {
				reply(out)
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
			if d == nil {
				fail(404, "设备不存在")
				return
			}
			if err := r.revokeGrantsLocked(h, d, g.ID); err != nil {
				fail(500, "保存失败，请重试")
				return
			}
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
			target := in.Grant
			if in.Action == "revoke-all" {
				target = ""
			}
			if err := r.revokeGrantsLocked(h, d, target); err != nil {
				fail(500, "保存失败，请重试")
				return
			}
			reply(map[string]bool{"ok": true})
		default:
			fail(404, "未知操作")
		}
	})
}

// An empty target revokes all saved grants for this device.
func (r *registry) revokeGrantsLocked(h *publicHub, d *deviceRecord, target string) error {
	before := *d
	removed := map[string]*grantRecord{}
	for id, g := range r.disk.Grants {
		if g.Device == d.ID && (target == "" || target == id) {
			removed[id] = g
			delete(r.disk.Grants, id)
		}
	}
	d.rotateGrants()
	if err := r.save(); err != nil {
		*d = before
		for id, g := range removed {
			r.disk.Grants[id] = g
		}
		return err
	}
	for id := range removed {
		r.dropGrantBoxLocked(id)
	}
	r.invalidateDevice(h, d.ID)
	return nil
}

// Called under registry.mu, after durable revocation.
func (r *registry) invalidateDevice(h *publicHub, id string) {
	r.revokeAdmissionsLocked(id)
	r.clearDeviceBoxesLocked(id)
	h.mu.Lock()
	defer h.mu.Unlock()
	if p := r.online[id]; p != nil {
		if p.instance == nil || p.instance == h.rooms[p.Room] {
			h.revokeRoomLocked(p.Room)
		}
		delete(r.online, id)
	}
	// Include hosts between registration and their first heartbeat.
	for roomID, room := range h.rooms {
		if room.device == id {
			h.revokeRoomLocked(roomID)
		}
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

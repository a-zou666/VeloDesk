package main

import (
	"embed"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"net"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"strings"
	"sync"
	"time"

	"github.com/skip2/go-qrcode"
)

//go:embed desktop/quality-tiers.json desktop/default-server.json
var desktopFiles embed.FS

type viewerPair struct {
	remote            *pinnedRemote
	key, room         string
	accessTicket      string
	ownerDevice       string
	grant             string
	resumePending     bool
	clipboardEnabled  bool
	diagnosticSession string
}

var capabilityPattern = regexp.MustCompile(`^[A-Za-z0-9_-]{43}$`)

func parseViewerPair(link string) (*viewerPair, error) {
	u, e := url.Parse(strings.TrimSpace(link))
	if e != nil || u.Scheme != "rdpplus" || u.Host != "pair" {
		return nil, errors.New("配对链接不正确")
	}
	q := u.Query()
	key, room := q.Get("key"), q.Get("room")
	if !capabilityPattern.MatchString(key) || (room != "" && !capabilityPattern.MatchString(room)) {
		return nil, errors.New("配对信息不完整")
	}
	port := q.Get("port")
	if port == "" {
		port = "8443"
	}
	remote, e := newPinnedRemote(enrollmentConfig{Server: "https://" + net.JoinHostPort(q.Get("host"), port), Pin: q.Get("pin")})
	if e != nil {
		return nil, e
	}
	return &viewerPair{remote: remote, key: key, room: room}, nil
}

// A method value captured by a diagnostic worker owns a snapshot of the
// admission, even if resume replaces the bridge's viewer while it uploads.
func (p viewerPair) request(method, path, body string) (int, string, error) {
	return p.requestPreferred(method, path, body, "")
}

func (p viewerPair) requestPreferred(method, path, body, prefer string) (int, string, error) {
	token := p.key
	remotePath := path
	if p.room != "" {
		token = clientCapability(p.key)
		separator := "?"
		if strings.Contains(path, "?") {
			separator = "&"
		}
		remotePath += separator + "room=" + url.QueryEscape(p.room)
		if method == "POST" && path == "/v1/offer" {
			body = sealSDP(p.key, "offer", secret(), body)
		}
	}
	code, out, e := p.remote.requestWithAccess(method, remotePath, token, body, p.accessTicket, prefer)
	if e == nil && code == 200 && p.room != "" && method == "GET" && strings.HasPrefix(path, "/v1/answer?id=") {
		out, _, e = openSDP(p.key, "answer", strings.TrimPrefix(path, "/v1/answer?id="), out)
	}
	return code, out, e
}

type managedChild struct {
	cmd  *exec.Cmd
	done chan struct{}
}

func launchChild(path, dir string, env []string, args ...string) (*managedChild, error) {
	log, e := os.OpenFile(filepath.Join(dir, filepath.Base(path)+".log"), os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0600)
	if e != nil {
		return nil, e
	}
	cmd := exec.Command(path, args...)
	cmd.Dir = filepath.Dir(path)
	cmd.Env = append(os.Environ(), env...)
	cmd.Stdout = log
	cmd.Stderr = log
	hideChild(cmd)
	if e = cmd.Start(); e != nil {
		log.Close()
		return nil, e
	}
	c := &managedChild{cmd: cmd, done: make(chan struct{})}
	go func() { cmd.Wait(); log.Close(); close(c.done) }()
	return c, nil
}
func (c *managedChild) exited() bool {
	if c == nil {
		return true
	}
	select {
	case <-c.done:
		return true
	default:
		return false
	}
}

type desktopBridge struct {
	diagnosticUploads                                 *desktopDiagnosticUploads
	mu                                                sync.Mutex
	token, origin, root, dir, profilePath, configPath string
	signalExecutable, hostExecutable                  string
	config                                            enrollmentConfig
	remote                                            *pinnedRemote
	signal, host                                      *managedChild
	sessionDir                                        string
	lastSeen                                          time.Time
	closingAt                                         time.Time
	trayManaged                                       bool
	trayOnly                                          bool
	exiting                                           bool
	parentAlive                                       func() bool
	viewers                                           map[string]*viewerPair
	sessions                                          map[string]string
	failure                                           string
	syntheticClipboard                                bool // Test fixture only; never reads the OS clipboard.
	adminSharing                                      bool
	clipboardText                                     string
}

func (d *desktopBridge) diagnostics() (map[string]any, error) {
	p, _ := readProfile(d.profilePath)
	sharing := d.host != nil && !d.host.exited() && d.signal != nil && !d.signal.exited()
	phase := "idle"
	if sharing {
		phase = "waiting"
		if b, e := os.ReadFile(filepath.Join(d.sessionDir, "host-status.txt")); e == nil {
			if value := strings.TrimSpace(string(b)); value != "" {
				phase = value
			}
		}
	}
	lines := []string{
		"RDPPlus 桌面诊断",
		"版本: " + version,
		"登录: " + map[bool]string{true: p.Username, false: "未登录"}[p.Username != ""],
		"本机设备码: " + map[bool]string{true: p.Device, false: "未生成"}[p.Device != ""],
		"共享: " + map[bool]string{true: "是", false: "否"}[sharing] + " / " + phase,
		"服务配置: " + map[bool]string{true: "已配置", false: "未配置"}[d.remote != nil],
		"最近错误: " + map[bool]string{true: d.failure, false: "无"}[d.failure != ""],
		"日志目录: " + d.sessionDir,
	}
	return map[string]any{"text": strings.Join(lines, "\n"), "logDir": d.sessionDir}, nil
}

func openLogDir(dir string) error {
	if runtime.GOOS != "windows" {
		return errors.New("当前系统不支持打开日志目录")
	}
	if _, err := os.Stat(dir); err != nil {
		return errors.New("日志目录暂不可用")
	}
	return exec.Command("explorer.exe", dir).Start()
}

func (d *desktopBridge) stopSharing() error {
	if d.host != nil && !d.host.exited() {
		if e := os.WriteFile(filepath.Join(d.sessionDir, "stop"), []byte("stop"), 0600); e != nil {
			return e
		}
		select {
		case <-d.host.done:
		case <-time.After(20 * time.Second):
			return errors.New("正在等待电脑释放键鼠，请稍候")
		}
	}
	if d.signal != nil && !d.signal.exited() {
		d.signal.cmd.Process.Kill()
		<-d.signal.done
	}
	d.signal = nil
	d.host = nil
	d.adminSharing = false
	return nil
}
func (d *desktopBridge) startSharing(admin bool) error {
	if d.host != nil && !d.host.exited() {
		return nil
	}
	if e := d.stopSharing(); e != nil {
		return e
	}
	directory, e := os.MkdirTemp(d.dir, "session-")
	if e != nil {
		return e
	}
	if e = protectDirectory(directory); e != nil {
		return e
	}
	d.sessionDir = directory
	d.failure = ""
	executable, e := os.Executable()
	if e != nil {
		return e
	}
	if d.signalExecutable != "" {
		executable = d.signalExecutable
	}
	args := []string{"--session-dir", directory, "--public-config", d.configPath, "--profile", d.profilePath}
	d.signal, e = launchChild(executable, directory, []string{fmt.Sprintf("RDPPLUS_SIGNAL_PARENT=%d", os.Getpid())}, args...)
	if e != nil {
		return e
	}
	ready := false
	for deadline := time.Now().Add(25 * time.Second); time.Now().Before(deadline); {
		if d.signal.exited() {
			break
		}
		_, conf := os.Stat(filepath.Join(directory, "host.conf"))
		_, pair := os.Stat(filepath.Join(directory, "pairing.txt"))
		_, info := os.Stat(filepath.Join(directory, "sharing.json"))
		if conf == nil && pair == nil && info == nil {
			ready = true
			break
		}
		time.Sleep(100 * time.Millisecond)
	}
	if !ready {
		d.stopSharing()
		return errors.New("共享启动失败，请检查登录或服务器配置；详情见会话日志")
	}
	env := []string{fmt.Sprintf("RDPPLUS_PARENT_PID=%d", os.Getpid()), "RDPPLUS_STOP_FILE=" + filepath.Join(directory, "stop"), "RDPPLUS_STATUS_FILE=" + filepath.Join(directory, "host-status.txt")}
	hostExecutable := d.hostExecutable
	if hostExecutable == "" {
		hostExecutable = filepath.Join(d.root, "rdpplus-host.exe")
	}
	if admin {
		d.host, e = launchAdminHost(hostExecutable, directory, os.Getpid())
	} else {
		d.host, e = launchChild(hostExecutable, directory, env, filepath.Join(directory, "host.conf"))
	}
	if e != nil {
		d.stopSharing()
		return e
	}
	ready = false
	for deadline := time.Now().Add(15 * time.Second); time.Now().Before(deadline); {
		if d.host.exited() || d.signal.exited() {
			break
		}
		status, err := os.ReadFile(filepath.Join(directory, "host-status.txt"))
		phase := strings.TrimSpace(string(status))
		if err == nil && (phase == "waiting" || phase == "connecting" || phase == "connected") {
			ready = true
			break
		}
		time.Sleep(50 * time.Millisecond)
	}
	if !ready {
		if err := d.stopSharing(); err != nil {
			return err
		}
		return errors.New("被控端未能就绪，请重试；详情见会话日志")
	}
	d.adminSharing = admin
	// A revoked credential or failed public agent also stops the active media channel.
	signal, host, session := d.signal, d.host, d.sessionDir
	go func() {
		select {
		case <-signal.done:
			os.WriteFile(filepath.Join(session, "stop"), []byte("stop"), 0600)
		case <-host.done:
			signal.cmd.Process.Kill()
		}
		// Unexpected stop (not via stopSharing, which clears d.signal first): say so
		// instead of silently showing "not sharing".
		d.mu.Lock()
		if d.signal == signal && !d.exiting {
			d.failure = "远程协助已意外停止：" + unexpectedStopReason(session) + "。请重新开启；详情见会话日志"
		}
		d.mu.Unlock()
	}()
	return nil
}

type desktopRequest struct {
	Action            string                   `json:"action"`
	Username          string                   `json:"username"`
	Password          string                   `json:"password"`
	Device            string                   `json:"device"`
	Code              string                   `json:"code"`
	Remember          bool                     `json:"remember"`
	Name              string                   `json:"name"`
	Grant             string                   `json:"grant"`
	Link              string                   `json:"link"`
	Handle            string                   `json:"handle"`
	ID                string                   `json:"id"`
	SessionID         string                   `json:"sessionId"`
	QualityChange     bool                     `json:"qualityChange,omitempty"`
	SDP               string                   `json:"sdp"`
	Prefer            string                   `json:"prefer"`
	Text              string                   `json:"text"`
	Enabled           bool                     `json:"enabled"`
	Admin             bool                     `json:"admin"`
	Lines             []string                 `json:"lines"`
	Quality           string                   `json:"quality"`
	Network           string                   `json:"network"`
	Recent            *viewerRecent            `json:"recent,omitempty"`
	Config            enrollmentConfig         `json:"config"`
	Events            []desktopDiagnosticEvent `json:"events"`
	DiagnosticSession string                   `json:"session"`
}

func (d *desktopBridge) action(in desktopRequest) (any, error) {
	if d.exiting && in.Action != "status" && in.Action != "tray-status" {
		return nil, errors.New("RDPPlus 正在退出")
	}
	// Network actions must snapshot the bridge state before making any remote
	// request.  handleAction already routes these here, while this guard keeps
	// direct callers of action safe as well.
	if isViewerNetworkAction(in.Action) {
		return d.handleViewerNetworkAction(in)
	}
	if in.Action == "shutdown" {
		d.exiting = true
		return map[string]bool{"ok": true}, d.stopSharing()
	}
	if in.Action == "tray-status" {
		phase := "idle"
		if d.host != nil && !d.host.exited() {
			phase = "sharing"
			if b, e := os.ReadFile(filepath.Join(d.sessionDir, "host-status.txt")); e == nil && strings.TrimSpace(string(b)) == "connected" {
				phase = "connected"
			}
		}
		return map[string]any{"phase": phase, "exiting": d.exiting}, nil
	}
	if in.Action == "open-window" {
		if d.trayOnly {
			return nil, errors.New("仅托盘模式不打开窗口")
		}
		return map[string]bool{"ok": true}, openDesktopWindow(d.origin+"/#"+d.token, filepath.Join(d.dir, "browser"))
	}
	if in.Action == "viewer-log" {
		return map[string]bool{"ok": true}, appendViewerLog(d.dir, in.Lines, time.Now())
	}
	if in.Action == "prefs" {
		return updateViewerPrefs(d.dir, in.Quality, in.Network, in.Recent)
	}
	if in.Action == "clear-recent" {
		prefs := readViewerPrefs(d.dir)
		if len(prefs.Recent) == 0 {
			return prefs, nil
		}
		prefs.Recent = []viewerRecent{}
		b, e := json.Marshal(prefs)
		if e != nil {
			return nil, e
		}
		path := filepath.Join(d.dir, "prefs.json")
		if e := os.WriteFile(path+".new", b, 0600); e != nil {
			return nil, e
		}
		return prefs, replacePrivateFile(path+".new", path)
	}
	if in.Action == "diagnostics" {
		return d.diagnostics()
	}
	if in.Action == "upload-diagnostics" {
		n, err := d.uploadDiagnosticsBounded(15 * time.Second)
		if err != nil {
			return map[string]any{"ok": false, "uploaded": n, "error": err.Error()}, nil
		}
		return map[string]any{"ok": true, "uploaded": n, "error": ""}, nil
	}
	if in.Action == "open-log" {
		return map[string]bool{"ok": true}, openLogDir(d.sessionDir)
	}
	p, e := readProfile(d.profilePath)
	if e != nil {
		return nil, e
	}
	call := func(req registryRequest, out any) error {
		if d.remote == nil {
			return errors.New("请设置服务器")
		}
		return registryCall(d.remote, p.Token, req, out)
	}
	result := map[string]any{"ok": true}
	switch in.Action {
	case "clipboard-get", "clipboard-set", "clipboard-enable":
		return d.clipboardAction(in)
	case "status":
		d.lastSeen = time.Now()
		d.closingAt = time.Time{}
		sharing := d.host != nil && !d.host.exited() && d.signal != nil && !d.signal.exited()
		out := map[string]any{"username": p.Username, "sharing": sharing, "device": p.Device, "configured": d.remote != nil, "server": d.config.Server, "pin": d.config.Pin, "name": p.Name, "saved": []map[string]string{}, "failure": d.failure, "tray": d.trayManaged, "exiting": d.exiting, "version": version}
		out["logDir"] = d.sessionDir
		out["canShare"] = p.Token != "" || d.config.EnrollmentToken != ""
		out["adminSharing"] = sharing && d.adminSharing
		for key, value := range unattendedStatusFor(p) {
			out[key] = value
		}
		if p.Token == "" {
			out["username"] = ""
		}
		items := []map[string]string{}
		for _, s := range p.Saved {
			items = append(items, map[string]string{"id": s.ID, "name": s.Name, "grant": s.Grant})
		}
		out["saved"] = items
		if sharing {
			var info map[string]any
			b, _ := os.ReadFile(filepath.Join(d.sessionDir, "sharing.json"))
			json.Unmarshal(b, &info)
			// Only expose presentation data. Session keys and network configuration
			// stay in the bridge, including the full device QR URI.
			out["info"] = map[string]any{"device": info["device"], "code": info["code"], "expires": info["expires"], "qr": info["qr"] != nil && info["qr"] != ""}
			b, _ = os.ReadFile(filepath.Join(d.sessionDir, "host-status.txt"))
			out["phase"] = strings.TrimSpace(string(b))
			if out["phase"] == "connected" {
				b, err := os.ReadFile(filepath.Join(d.sessionDir, "rdpplus-host.exe.log"))
				if err == nil {
					out["controller"] = controllerPresentation(string(b))
				}
			}
		}
		return out, nil
	case "unattended-status":
		out := unattendedStatusFor(p)
		if p.Token != "" && d.remote != nil && p.Device != "" {
			var remote remoteHostState
			if err := call(registryRequest{Action: "host-status", Device: p.Device}, &remote); err != nil {
				out["unattendedReady"] = false
				out["hostError"] = strings.TrimSpace(out["hostError"].(string) + "\n" + err.Error())
			} else {
				// A successful local disable is authoritative for the UI. The
				// remote revoke may lag or fail, and must not turn the local off
				// state back on.
				localEnabled, _ := out["unattendedEnabled"].(bool)
				out["revision"] = remote.Revision
				if localEnabled {
					out["unattendedEnabled"] = remote.Enabled
				}
				out["unattendedReady"] = localEnabled && remote.Enabled && remote.Ready
			}
		}
		return out, nil
	case "unattended-set":
		if in.Enabled {
			if d.host != nil && !d.host.exited() {
				if e = d.stopSharing(); e != nil {
					return nil, e
				}
			}
			if e = d.provisionUnattended(&p); e != nil {
				return nil, e
			}
			if e = saveProfile(d.profilePath, p); e != nil {
				return nil, e
			}
		} else if e = d.disableUnattended(&p); e != nil {
			return nil, e
		}
		return unattendedStatusFor(p), nil
	case "register", "login":
		if d.host != nil && !d.host.exited() {
			return nil, errors.New("请先停止共享")
		}
		if len(in.Password) < 10 || len(in.Password) > 256 {
			return nil, errors.New("密码需要 10–256 个字符")
		}
		salt := tokenHash(secret())
		if in.Action == "login" {
			var s struct {
				Salt string `json:"salt"`
			}
			if e = call(registryRequest{Action: "salt", Username: in.Username}, &s); e != nil {
				return nil, e
			}
			salt = s.Salt
		}
		login, vault, e := accountKeys(in.Password, salt)
		if e != nil {
			return nil, e
		}
		var out struct {
			Token    string `json:"token"`
			Username string `json:"username"`
		}
		if e = call(registryRequest{Action: in.Action, Username: in.Username, Password: login, Salt: salt}, &out); e != nil {
			return nil, e
		}
		var enrollmentWarning error
		if p.Username != "" && p.Username != out.Username {
			// Tear down the old device enrollment while its bearer and vault
			// are still available. A failed remote revoke is reported below,
			// but it must not prevent the account switch from completing.
			enrollmentWarning = d.disableUnattended(&p)
			p.Device = ""
			p.DeviceToken = ""
			p.Revision = 0
			p.Unattended = false
		}
		p.Username = out.Username
		p.Token = out.Token
		p.Vault = vault
		if in.Action == "login" {
			if warning := d.syncLoginEnrollment(&p); warning != nil {
				enrollmentWarning = errors.Join(enrollmentWarning, warning)
			}
		}
		if enrollmentWarning != nil {
			result["unattendedError"] = enrollmentWarning.Error()
		}
		return result, saveProfile(d.profilePath, p)
	case "logout":
		if e = d.stopSharing(); e != nil {
			return nil, e
		}
		var logoutErr, enrollmentErr error
		if p.Token != "" {
			enrollmentErr = d.disableUnattended(&p)
			logoutErr = call(registryRequest{Action: "logout"}, &result)
		}
		p.Token = ""
		p.Vault = ""
		if err := errors.Join(enrollmentErr, logoutErr); err != nil {
			result["unattendedError"] = err.Error()
		}
		return result, saveProfile(d.profilePath, p)
	case "configure":
		if d.host != nil && !d.host.exited() {
			return nil, errors.New("请先停止共享")
		}
		remote, e := newPinnedRemote(in.Config)
		if e != nil {
			return nil, e
		}
		b, _ := json.Marshal(in.Config)
		if e = os.WriteFile(d.configPath+".new", b, 0600); e != nil {
			return nil, e
		}
		if e = replacePrivateFile(d.configPath+".new", d.configPath); e != nil {
			return nil, e
		}
		if d.remote != nil {
			d.remote.client.CloseIdleConnections()
		}
		d.remote = remote
		d.config = in.Config
		// Device IDs and saved grants belong to one server and must not cross servers.
		p = clientProfile{Name: p.Name}
		return result, saveProfile(d.profilePath, p)
	case "share":
		if p.Token == "" && d.config.EnrollmentToken == "" {
			return nil, errors.New("请先登录账号")
		}
		return result, d.startSharing(in.Admin)
	case "stop":
		return result, d.stopSharing()
	case "window-closed":
		if d.trayManaged {
			if pair := d.viewers[in.Handle]; pair != nil {
				// The page closes its own WebRTC peer. Forget only that view's handles.
				pair.remote.client.CloseIdleConnections()
				delete(d.viewers, in.Handle)
				delete(d.sessions, in.Handle)
			}
			return result, nil
		}
		err := d.stopSharing()
		d.closingAt = time.Now()
		return result, err
	case "devices":
		var out map[string]any
		e = call(registryRequest{Action: "devices"}, &out)
		if out != nil {
			if items, ok := out["devices"].([]any); ok {
				for _, item := range items {
					if v, ok := item.(map[string]any); ok {
						delete(v, "box")
					}
				}
			}
		}
		return out, e
	case "delete-device":
		device := strings.TrimSpace(in.Device)
		if device == "" {
			return nil, errors.New("设备标识不能为空")
		}
		if e = call(registryRequest{Action: "delete-device", Device: device}, &result); e != nil {
			return nil, e
		}
		kept := make([]savedDevice, 0, len(p.Saved))
		changed := false
		var revokeErr error
		if p.Device == device {
			// The service may have disabled but retained this enrollment.
			// Never revoke a different device on an account switch.
			state, err := helperExchange("status", nil)
			if err == nil && state.Enrolled && state.Device == device {
				state, revokeErr = helperExchange("revoke", nil)
				if revokeErr == nil && state.Enrolled {
					revokeErr = errors.New("无人值守服务未确认撤销")
				}
			} else if err != nil && p.Unattended {
				revokeErr = err
			}
			p.Device, p.DeviceToken, p.Revision, p.Unattended = "", "", 0, false
			changed = true
		}
		for _, s := range p.Saved {
			if s.ID == device {
				changed = true
				continue
			}
			kept = append(kept, s)
		}
		if changed {
			p.Saved = kept
			return result, errors.Join(revokeErr, saveProfile(d.profilePath, p))
		}
		return result, nil
	case "rename-device":
		device, name := strings.TrimSpace(in.Device), strings.TrimSpace(in.Name)
		if device == "" || name == "" {
			return nil, errors.New("设备标识和名称不能为空")
		}
		var renamed struct {
			Name string `json:"name"`
		}
		if e = call(registryRequest{Action: "rename-device", Device: device, Name: name}, &renamed); e != nil {
			return nil, e
		}
		changed := false
		for i := range p.Saved {
			if p.Saved[i].ID == device && p.Saved[i].Name != renamed.Name {
				p.Saved[i].Name = renamed.Name
				changed = true
			}
		}
		if changed {
			return map[string]any{"ok": true, "device": device, "name": renamed.Name}, saveProfile(d.profilePath, p)
		}
		return map[string]any{"ok": true, "device": device, "name": renamed.Name}, nil
	case "resolve":
		var out struct {
			Box          string `json:"box"`
			Salt         string `json:"salt"`
			Name         string `json:"name"`
			Grant        string `json:"grant"`
			Token        string `json:"grantToken"`
			Key          string `json:"grantKey"`
			AccessTicket string `json:"accessTicket"`
		}
		e = call(registryRequest{Action: "resolve", Device: in.Device, Code: in.Code, Remember: in.Remember, Name: p.Name, Kind: "windows"}, &out)
		if e != nil {
			return nil, e
		}
		key, e := guestKey(in.Code, out.Salt)
		if e != nil {
			return nil, e
		}
		link, e := openBox(key, out.Box)
		if e != nil {
			return nil, e
		}
		if in.Remember {
			p.Saved = append(p.Saved, savedDevice{ID: in.Device, Name: out.Name, Grant: out.Grant, Token: out.Token, Key: out.Key})
			if e = saveProfile(d.profilePath, p); e != nil {
				return nil, e
			}
		}
		return d.newViewerWithAdmission(link, out.AccessTicket)
	case "owned", "owner-connect":
		var owner struct {
			Box          string `json:"box"`
			AccessTicket string `json:"accessTicket"`
		}
		if e = call(registryRequest{Action: "owner-connect", Device: in.Device}, &owner); e != nil {
			return nil, e
		}
		link, err := openBox(p.Vault, owner.Box)
		if err != nil {
			return nil, err
		}
		return d.openViewer(link, owner.AccessTicket, in.Device)
	case "saved":
		for _, s := range p.Saved {
			if s.Grant == in.Grant {
				var out struct {
					Box          string `json:"box"`
					AccessTicket string `json:"accessTicket"`
				}
				if e = call(registryRequest{Action: "grant-connect", Grant: s.Grant, GrantToken: s.Token}, &out); e != nil {
					return nil, e
				}
				link, e := openBox(s.Key, out.Box)
				if e != nil {
					return nil, e
				}
				return d.openViewerWithGrant(link, out.AccessTicket, "", in.Grant)
			}
		}
		return nil, errors.New("找不到保存的授权")
	case "grant-capabilities":
		var out map[string]any
		e = call(registryRequest{Action: in.Action}, &out)
		return out, e
	case "grant-revoke":
		for _, s := range p.Saved {
			if s.Grant == in.Grant {
				if e = call(registryRequest{Action: "grant-revoke", Grant: s.Grant, GrantToken: s.Token}, &result); e != nil {
					return nil, e
				}
				kept := []savedDevice{}
				for _, v := range p.Saved {
					if v.Grant != in.Grant {
						kept = append(kept, v)
					}
				}
				p.Saved = kept
				return result, saveProfile(d.profilePath, p)
			}
		}
		return nil, errors.New("找不到保存的授权")
	case "forget":
		kept := []savedDevice{}
		for _, s := range p.Saved {
			if s.Grant != in.Grant {
				kept = append(kept, s)
			}
		}
		p.Saved = kept
		return result, saveProfile(d.profilePath, p)
	case "grants", "revoke", "revoke-all":
		device := in.Device
		if device == "" {
			device = p.Device
		}
		var out map[string]any
		e = call(registryRequest{Action: in.Action, Device: device, DeviceToken: p.DeviceToken, Grant: in.Grant}, &out)
		return out, e
	case "pair":
		return d.newViewer(in.Link)
	case "viewer-info":
		pair := d.viewers[in.Handle]
		if pair == nil {
			return nil, errors.New("会话已关闭")
		}
		return d.viewerInfo(in.Handle, pair)
	case "answer":
		return viewerAnswer(d.viewers[in.Handle], d.sessions[in.Handle], in.Prefer)
	case "offer", "disconnect", "reconnect":
		pair := d.viewers[in.Handle]
		if pair == nil {
			return nil, errors.New("会话已关闭")
		}
		if in.Action == "disconnect" || in.Action == "reconnect" {
			sessionID := d.sessions[in.Handle]
			code, out := 204, ""
			if sessionID != "" {
				var e error
				code, out, e = pair.request("DELETE", "/v1/session?id="+url.QueryEscape(sessionID), "")
				if e != nil {
					return nil, errors.New("信令连接失败")
				}
				if code == 409 {
					code, out = 204, ""
				}
			}
			if in.Action == "disconnect" {
				pair.remote.client.CloseIdleConnections()
				delete(d.viewers, in.Handle)
				delete(d.sessions, in.Handle)
			} else {
				delete(d.sessions, in.Handle)
			}
			if code >= 400 {
				return nil, fmt.Errorf("连接失败 (%d)，请确认电脑正在共享且没有其他连接", code)
			}
			return map[string]any{"status": code, "body": out}, nil
		}
		if d.sessions[in.Handle] != "" {
			return nil, errors.New("已经发送连接请求")
		}
		code, out, e := pair.request("POST", "/v1/offer", in.SDP)
		if e != nil {
			return nil, errors.New("信令连接失败")
		}
		if code == 201 {
			if !capabilityPattern.MatchString(out) {
				return nil, errors.New("会话标识无效")
			}
			d.sessions[in.Handle] = out
		}
		if code >= 400 {
			return nil, fmt.Errorf("连接失败 (%d)，请确认电脑正在共享且没有其他连接", code)
		}
		return map[string]any{"status": code, "body": out}, nil
	case "qr":
		if d.host == nil || d.host.exited() {
			return nil, errors.New("请先允许连接")
		}
		var info struct {
			QR string `json:"qr"`
		}
		b, e := os.ReadFile(filepath.Join(d.sessionDir, "sharing.json"))
		if e != nil {
			return nil, e
		}
		if e = json.Unmarshal(b, &info); e != nil {
			return nil, e
		}
		png, e := qrcode.Encode(info.QR, qrcode.Medium, 280)
		return map[string]string{"image": "data:image/png;base64," + base64.StdEncoding.EncodeToString(png)}, e
	default:
		return nil, errors.New("未知操作")
	}
}
func viewerAnswer(pair *viewerPair, session, prefer string) (any, error) {
	if pair == nil || !validRoomID(session) {
		return nil, errors.New("会话已关闭")
	}
	code, out, err := pair.requestPreferred("GET", "/v1/answer?id="+url.QueryEscape(session), "", prefer)
	if err != nil {
		return nil, errors.New("信令连接失败")
	}
	if code >= 400 {
		return nil, fmt.Errorf("连接失败 (%d)，请确认电脑正在共享且没有其他连接", code)
	}
	return map[string]any{"status": code, "body": out}, nil
}

func isViewerNetworkAction(action string) bool {
	switch action {
	case "answer", "offer", "disconnect", "reconnect", "resume-connect":
		return true
	default:
		return false
	}
}

const expiredGuestResumeMessage = "当前会话已过期，请重新输入设备码和验证码连接"

func staleResumeFailure(status int, err error) bool {
	if status == http.StatusUnauthorized || status == http.StatusForbidden || status == http.StatusNotFound || status == http.StatusGone {
		return true
	}
	var registryErr registryStatus
	if errors.As(err, &registryErr) {
		return staleResumeFailure(registryErr.code, nil)
	}
	if err == nil {
		return false
	}
	lower := strings.ToLower(err.Error())
	return strings.Contains(lower, "会话已失效") || strings.Contains(lower, "会话已过期") ||
		strings.Contains(lower, "授权已失效") || strings.Contains(lower, "stale session")
}

func (d *desktopBridge) resumeConnect(in desktopRequest, pair *viewerPair, pairSnapshot *viewerPair, session string, remote *pinnedRemote, profilePath string) (any, error) {
	protected := pairSnapshot.ownerDevice != "" || pairSnapshot.grant != ""
	if !protected && pairSnapshot.accessTicket == "" {
		// This is the only resume path that retains the old unprotected-room
		// reconnect behavior.
		return d.handleViewerNetworkAction(desktopRequest{Action: "reconnect", Handle: in.Handle})
	}
	if pairSnapshot.ownerDevice != "" && in.Device != pairSnapshot.ownerDevice {
		return nil, errors.New("需要重新获取连接授权")
	}
	if !validRoomID(session) || in.SessionID != session || pairSnapshot.accessTicket == "" {
		if protected && !in.QualityChange {
			return d.freshAdmission(in, pair, pairSnapshot, session, remote, profilePath)
		}
		if protected {
			return nil, errors.New("需要重新获取连接授权")
		}
		return nil, errors.New(expiredGuestResumeMessage)
	}

	var resume struct {
		AccessTicket string `json:"accessTicket"`
	}
	var status int
	var err error
	if pairSnapshot.ownerDevice != "" {
		if remote == nil {
			return nil, errors.New("请设置服务器")
		}
		profile, profileErr := readProfile(profilePath)
		if profileErr != nil {
			return nil, profileErr
		}
		err = registryCall(remote, profile.Token, registryRequest{Action: "resume-connect", Device: pairSnapshot.ownerDevice, SessionID: session}, &resume)
		if err != nil && !in.QualityChange && staleResumeFailure(0, err) {
			return d.freshAdmission(in, pair, pairSnapshot, session, remote, profilePath)
		}
	} else {
		status, body, requestErr := pairSnapshot.request("POST", "/v1/resume?id="+url.QueryEscape(session), "")
		err = requestErr
		if err == nil && (status != http.StatusOK || json.Unmarshal([]byte(body), &resume) != nil) {
			err = errors.New("恢复会话授权失败")
		}
		if !in.QualityChange && staleResumeFailure(status, requestErr) {
			if protected {
				return d.freshAdmission(in, pair, pairSnapshot, session, remote, profilePath)
			}
			return nil, errors.New(expiredGuestResumeMessage)
		}
	}
	if err != nil {
		if !protected && staleResumeFailure(status, err) {
			return nil, errors.New(expiredGuestResumeMessage)
		}
		if !protected {
			return nil, errors.New("恢复会话授权失败")
		}
		return nil, err
	}
	if !validRoomID(resume.AccessTicket) {
		if !protected {
			return nil, errors.New("恢复会话授权失败")
		}
		return nil, errors.New("恢复会话授权无效")
	}

	next := *pairSnapshot
	next.accessTicket = resume.AccessTicket
	next.resumePending = true
	info, err := d.viewerInfo(in.Handle, &next)
	if err != nil {
		return nil, err
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.viewers[in.Handle] != pair || d.sessions[in.Handle] != session {
		return nil, errors.New("会话已关闭")
	}
	// Keep the prior exchange association until the replacement offer commits
	// so a failed offer retry still satisfies resume-connect.
	d.viewers[in.Handle] = &next
	return info, nil
}

func (d *desktopBridge) freshAdmission(in desktopRequest, pair *viewerPair, pairSnapshot *viewerPair, session string, remote *pinnedRemote, profilePath string) (any, error) {
	if remote == nil {
		return nil, errors.New("请设置服务器")
	}
	profile, err := readProfile(profilePath)
	if err != nil {
		return nil, err
	}
	var admission struct {
		Box          string `json:"box"`
		AccessTicket string `json:"accessTicket"`
	}
	ownerDevice, grantID := pairSnapshot.ownerDevice, pairSnapshot.grant
	var grantKey, grantToken string
	if ownerDevice != "" {
		err = registryCall(remote, profile.Token, registryRequest{Action: "owner-connect", Device: ownerDevice}, &admission)
		if err != nil {
			return nil, err
		}
		link, openErr := openBox(profile.Vault, admission.Box)
		if openErr != nil {
			return nil, openErr
		}
		return d.commitFreshAdmission(in, pair, pairSnapshot, session, link, admission.AccessTicket, ownerDevice, grantID)
	}
	for _, saved := range profile.Saved {
		if saved.Grant == grantID {
			grantKey = saved.Key
			grantToken = saved.Token
			break
		}
	}
	if grantKey == "" {
		return nil, errors.New("找不到保存的授权")
	}
	err = registryCall(remote, profile.Token, registryRequest{Action: "grant-connect", Grant: grantID, GrantToken: grantToken}, &admission)
	if err != nil {
		return nil, err
	}
	link, err := openBox(grantKey, admission.Box)
	if err != nil {
		return nil, err
	}
	return d.commitFreshAdmission(in, pair, pairSnapshot, session, link, admission.AccessTicket, "", grantID)
}

func (d *desktopBridge) commitFreshAdmission(in desktopRequest, pair *viewerPair, pairSnapshot *viewerPair, session, link, accessTicket, ownerDevice, grant string) (any, error) {
	next, err := d.newViewerPair(link, accessTicket, ownerDevice, grant)
	if err != nil {
		return nil, err
	}
	info, err := d.viewerInfo(in.Handle, next)
	if err != nil {
		return nil, err
	}
	if result, ok := info.(map[string]any); ok {
		result["freshAdmission"] = true
	}
	if session != "" {
		// The old exchange is no longer needed.  This is deliberately best
		// effort because the new admission is already independent of it.
		_, _, _ = pairSnapshot.request("DELETE", "/v1/session?id="+url.QueryEscape(session), "")
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.viewers[in.Handle] != pair || d.sessions[in.Handle] != session {
		return nil, errors.New("会话已变化，请重试")
	}
	d.viewers[in.Handle] = next
	delete(d.sessions, in.Handle)
	return info, nil
}

// Viewer HTTP calls can be long polls or can block on a remote server. Keep
// only a snapshot under the bridge mutex, then commit the result if the same
// handle and session generation are still installed.
func (d *desktopBridge) handleViewerNetworkAction(in desktopRequest) (any, error) {
	d.mu.Lock()
	if d.exiting {
		d.mu.Unlock()
		return nil, errors.New("RDPPlus 正在退出")
	}
	pair := d.viewers[in.Handle]
	if pair == nil {
		d.mu.Unlock()
		return nil, errors.New("会话已关闭")
	}
	pairSnapshot := *pair
	session := d.sessions[in.Handle]
	remote := d.remote
	profilePath := d.profilePath
	d.mu.Unlock()

	switch in.Action {
	case "answer":
		result, err := viewerAnswer(&pairSnapshot, session, in.Prefer)
		d.mu.Lock()
		defer d.mu.Unlock()
		if d.viewers[in.Handle] != pair || d.sessions[in.Handle] != session {
			return nil, errors.New("会话已关闭")
		}
		return result, err

	case "disconnect", "reconnect":
		code, out := 204, ""
		if session != "" {
			var err error
			code, out, err = pairSnapshot.request("DELETE", "/v1/session?id="+url.QueryEscape(session), "")
			if err != nil {
				return nil, errors.New("信令连接失败")
			}
			if code == http.StatusConflict {
				code, out = http.StatusNoContent, ""
			}
		}
		if code >= 400 {
			return nil, fmt.Errorf("连接失败 (%d)，请确认电脑正在共享且没有其他连接", code)
		}
		d.mu.Lock()
		defer d.mu.Unlock()
		if d.viewers[in.Handle] != pair || d.sessions[in.Handle] != session {
			return nil, errors.New("会话已变化，请重试")
		}
		if in.Action == "disconnect" {
			pairSnapshot.remote.client.CloseIdleConnections()
			delete(d.viewers, in.Handle)
		}
		delete(d.sessions, in.Handle)
		return map[string]any{"status": code, "body": out}, nil

	case "offer":
		if session != "" && !pairSnapshot.resumePending {
			return nil, errors.New("已经发送连接请求")
		}
		code, out, err := pairSnapshot.request("POST", "/v1/offer", in.SDP)
		if err != nil {
			return nil, errors.New("信令连接失败")
		}
		if code == http.StatusCreated && !capabilityPattern.MatchString(out) {
			return nil, errors.New("会话标识无效")
		}
		if code >= 400 {
			return nil, fmt.Errorf("连接失败 (%d)，请确认电脑正在共享且没有其他连接", code)
		}
		if code == http.StatusCreated {
			d.mu.Lock()
			current := d.viewers[in.Handle] == pair && d.sessions[in.Handle] == session
			if current {
				if pair.resumePending {
					next := *pair
					next.resumePending = false
					d.viewers[in.Handle] = &next
				}
				d.sessions[in.Handle] = out
			}
			d.mu.Unlock()
			if !current {
				// The successful offer belongs to a stale generation. Revoke it
				// without holding the bridge lock, then make the race visible.
				_, _, _ = pairSnapshot.request("DELETE", "/v1/session?id="+url.QueryEscape(out), "")
				return nil, errors.New("会话已变化，请重试")
			}
		}
		return map[string]any{"status": code, "body": out}, nil

	case "resume-connect":
		return d.resumeConnect(in, pair, &pairSnapshot, session, remote, profilePath)
	}
	return nil, errors.New("未知操作")
}

func (d *desktopBridge) handleAction(in desktopRequest) (any, error) {
	if isViewerNetworkAction(in.Action) {
		return d.handleViewerNetworkAction(in)
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.action(in)
}

func (d *desktopBridge) newViewer(link string) (any, error) {
	return d.newViewerWithAdmission(link, "")
}
func (d *desktopBridge) newViewerWithAdmission(link, accessTicket string) (any, error) {
	return d.openViewer(link, accessTicket, "")
}
func (d *desktopBridge) openViewer(link, accessTicket, device string) (any, error) {
	return d.openViewerWithGrant(link, accessTicket, device, "")
}
func (d *desktopBridge) newViewerPair(link, accessTicket, device, grant string) (*viewerPair, error) {
	pair, e := parseViewerPair(link)
	if e != nil {
		return nil, e
	}
	if accessTicket != "" && (!validRoomID(accessTicket) || d.remote == nil || pair.room == "" ||
		pair.remote.config.Server != d.remote.config.Server || !strings.EqualFold(pair.remote.config.Pin, d.remote.config.Pin)) {
		return nil, errors.New("授权与中继服务器不匹配")
	}
	pair.accessTicket, pair.ownerDevice, pair.grant = accessTicket, device, grant
	pair.diagnosticSession, e = newDiagnosticUUID()
	if e != nil {
		return nil, e
	}
	return pair, nil
}
func (d *desktopBridge) openViewerWithGrant(link, accessTicket, device, grant string) (any, error) {
	if len(d.viewers) >= 8 {
		return nil, errors.New("请关闭其他连接后重试")
	}
	pair, e := d.newViewerPair(link, accessTicket, device, grant)
	if e != nil {
		return nil, e
	}
	handle := secret()
	info, e := d.viewerInfo(handle, pair)
	if e != nil {
		return nil, e
	}
	d.viewers[handle] = pair
	return info, nil
}
func (d *desktopBridge) viewerInfo(handle string, pair *viewerPair) (any, error) {
	ice := []any{}
	var rdptRelay []string
	if pair.room != "" {
		code, out, e := pair.request("GET", "/v1/ice", "")
		if e != nil || code != 200 {
			return nil, errors.New("无法获取中继配置")
		}
		var cfg iceConfig
		if e = json.Unmarshal([]byte(out), &cfg); e != nil {
			return nil, e
		}
		if !cfg.validRelay(pair.accessTicket != "") {
			return nil, errors.New("服务器没有提供有效中继线路")
		}
		ice = append(ice, map[string]any{"urls": cfg.URLs[:1], "username": cfg.Username, "credential": cfg.Password})
		rdptRelay = cfg.RdptRelay[:1]
	}
	if len(ice) == 0 {
		return nil, errors.New("此连接需要配置服务器中继")
	}
	// rdptRelay: RDPT relay entries for the Windows viewer (rdpt_viewer.hpp); the TURN
	// credentials above authenticate the viewer to it.
	out := map[string]any{"handle": handle, "diagnosticSession": pair.diagnosticSession, "diagnosticScope": diagnosticServerScope(pair.remote), "iceServers": ice, "relay": true, "rdptRelay": rdptRelay}
	if pair.grant != "" {
		out["grant"] = pair.grant
	}
	return out, nil
}
func (d *desktopBridge) handler() http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		w.Header().Set("Referrer-Policy", "no-referrer")
		w.Header().Set("Content-Security-Policy", "default-src 'self'; script-src 'self'; style-src 'self'; img-src 'self' data:; connect-src 'self'; media-src 'self' blob:; frame-ancestors 'none'; base-uri 'none'")
		if "http://"+r.Host != d.origin {
			http.Error(w, "Invalid host", 403)
			return
		}
		if r.URL.Path == "/api" {
			if r.Method != "POST" || r.Header.Get("Origin") != d.origin || !authorized(r, d.token) {
				http.Error(w, "Unauthorized", 403)
				return
			}
			var in desktopRequest
			if e := json.NewDecoder(http.MaxBytesReader(w, r.Body, maxSDP)).Decode(&in); e != nil {
				http.Error(w, "Invalid request", 400)
				return
			}
			if in.Action == "viewer-diag" {
				out, err := d.uploadViewerDiagnostics(in)
				w.Header().Set("Content-Type", "application/json")
				if err != nil {
					w.WriteHeader(http.StatusBadRequest)
					json.NewEncoder(w).Encode(map[string]string{"error": err.Error()})
					return
				}
				json.NewEncoder(w).Encode(out)
				return
			}
			if in.Action == "upload-diagnostics" {
				n, err := d.uploadDiagnosticsBounded(15 * time.Second)
				w.Header().Set("Content-Type", "application/json")
				if err != nil {
					json.NewEncoder(w).Encode(map[string]any{"ok": false, "uploaded": n, "error": err.Error()})
					return
				}
				json.NewEncoder(w).Encode(map[string]any{"ok": true, "uploaded": n, "error": ""})
				return
			}
			if in.Action == "shutdown" || in.Action == "stop" || in.Action == "logout" || in.Action == "window-closed" {
				d.mu.Lock()
				sharing := d.host != nil && !d.host.exited()
				d.mu.Unlock()
				if sharing {
					if _, err := d.uploadDiagnosticsBounded(2 * time.Second); err != nil {
						log.Printf("DIAG shutdown_flush_failed error=%v", err)
					}
				}
			}
			if values := r.Header.Values("Prefer"); len(values) != 0 {
				in.Prefer = ""
				if len(values) == 1 {
					in.Prefer = strings.TrimSpace(values[0])
				}
			}
			out, e := d.handleAction(in)
			w.Header().Set("Content-Type", "application/json")
			if e != nil {
				w.WriteHeader(400)
				json.NewEncoder(w).Encode(map[string]string{"error": e.Error()})
				return
			}
			json.NewEncoder(w).Encode(out)
			return
		}
		if r.Method != "GET" {
			http.Error(w, "Method not allowed", 405)
			return
		}
		// 0.4 native distribution does not embed or serve browser UI resources.
		http.NotFound(w, r)
	})
}
func runDesktop(configFile, directory string, trayOnly bool) error {
	root, e := os.Executable()
	if e != nil {
		return e
	}
	root = filepath.Dir(root)
	directory, e = filepath.Abs(directory)
	if e != nil {
		return e
	}
	if e = os.MkdirAll(directory, 0700); e != nil {
		return e
	}
	if e = protectDirectory(directory); e != nil {
		return e
	}
	d := &desktopBridge{token: secret(), root: root, dir: directory, profilePath: filepath.Join(directory, "profile.dat"), configPath: filepath.Join(directory, "server.json"), lastSeen: time.Now(), viewers: map[string]*viewerPair{}, sessions: map[string]string{}}
	// Explicit --tray-only disables bridge window commands. A tray parent
	// sets RDPPLUS_TRAY_ONLY to suppress startup UI but can still request
	// open-window later in response to an authenticated user click.
	d.trayOnly = trayOnly
	trayOnly = trayOnly || os.Getenv("RDPPLUS_TRAY_ONLY") == "1"
	d.trayManaged = trayOnly || os.Getenv("RDPPLUS_DESKTOP_TRAY") == "1"
	alive, closeParent := desktopParent()
	defer closeParent()
	if !trayOnly || os.Getenv("RDPPLUS_DESKTOP_PARENT") != "" {
		d.parentAlive = alive
	}
	unlock, e := lockDesktop(directory)
	if e != nil {
		var previous struct {
			URL string `json:"url"`
		}
		if !d.trayManaged {
			if b, readErr := os.ReadFile(filepath.Join(directory, "window.json")); readErr == nil && json.Unmarshal(b, &previous) == nil {
				if target, parseErr := url.Parse(previous.URL); parseErr == nil && target.Scheme == "http" && target.Hostname() == "127.0.0.1" {
					return openDesktopWindow(previous.URL, filepath.Join(directory, "browser"))
				}
			}
		}
		return e
	}
	defer unlock()
	if !d.trayManaged {
		defer func() {
			d.mu.Lock()
			defer d.mu.Unlock()
			d.stopSharing()
		}()
	}
	b, e := os.ReadFile(d.configPath)
	if os.IsNotExist(e) {
		if configFile != "" {
			b, e = os.ReadFile(configFile)
		} else {
			b, e = desktopFiles.ReadFile("desktop/default-server.json")
		}
	}
	if e == nil {
		if e = json.Unmarshal(b, &d.config); e != nil {
			return e
		}
		d.remote, e = newPinnedRemote(d.config)
		if e == nil {
			if e = os.WriteFile(d.configPath, b, 0600); e != nil {
				return e
			}
		}
	}
	listener, e := net.Listen("tcp4", "127.0.0.1:0")
	if e != nil {
		return e
	}
	defer listener.Close()
	done := make(chan struct{})
	defer close(done)
	go d.runDesktopDiagnosticUploads(done)
	d.origin = "http://" + listener.Addr().String()
	server := &http.Server{Handler: d.handler(), ReadHeaderTimeout: 5 * time.Second, ReadTimeout: 12 * time.Second, WriteTimeout: 60 * time.Second, IdleTimeout: 30 * time.Second, MaxHeaderBytes: 8192}
	go func() {
		ticker := time.NewTicker(time.Second)
		defer ticker.Stop()
		for {
			select {
			case <-done:
				return
			case <-ticker.C:
			}
			d.mu.Lock()
			expired := d.shouldExit(time.Now())
			if expired {
				d.exiting = true
			}
			d.mu.Unlock()
			if expired {
				server.Close()
				return
			}
		}
	}()
	windowState, _ := json.Marshal(map[string]string{"url": d.origin + "/#" + d.token})
	if e = os.WriteFile(filepath.Join(directory, "window.json"), windowState, 0600); e != nil {
		return e
	}
	serveDone := make(chan error, 1)
	go func() { serveDone <- server.Serve(listener) }()
	defer server.Close()
	if !d.trayManaged {
		if e = openDesktopWindow(d.origin+"/#"+d.token, filepath.Join(directory, "browser")); e != nil {
			return e
		}
	}
	e = <-serveDone
	if errors.Is(e, http.ErrServerClosed) {
		return nil
	}
	return e
}

// unexpectedStopReason summarises why sharing ended from the session logs.
func unexpectedStopReason(session string) string {
	logs, _ := filepath.Glob(filepath.Join(session, "*.log"))
	reason := ""
	for _, name := range logs {
		b, e := os.ReadFile(name)
		if e != nil {
			continue
		}
		for _, line := range strings.Split(string(b), "\n") {
			if i := strings.Index(line, "sharing stopped:"); i >= 0 {
				reason = strings.TrimSpace(line[i+len("sharing stopped:"):])
			} else if strings.Contains(line, "Signal rejected host: 401") {
				reason = "本地服务认证失败"
			}
		}
	}
	switch {
	case reason == "":
		return "后台程序已退出"
	case strings.Contains(reason, "(401)") || strings.Contains(reason, "(403)"):
		return "账号登录或设备授权已失效，请重新登录"
	default:
		return reason
	}
}

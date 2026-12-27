package main

import (
	"bytes"
	"context"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"time"

	"golang.org/x/crypto/bcrypt"
)

type unattendedEnrollment struct {
	Version        int    `json:"version"`
	Enabled        bool   `json:"enabled"`
	Device         string `json:"device"`
	Revision       int64  `json:"revision"`
	OwnerSID       string `json:"ownerSid"`
	HostCredential string `json:"hostCredential"`
	DeviceBoxKey   string `json:"deviceBoxKey"`
	Server         string `json:"server"`
	Pin            string `json:"pin"`
}

// W3 is the only writer. It checks the private directory and file ACLs,
// then protects each credential separately with LocalSystem user-scope DPAPI.
func loadUnattendedEnrollment(root string) (unattendedEnrollment, error) {
	var e unattendedEnrollment
	file, err := os.Open(filepath.Join(root, "enrollment.dat"))
	if err != nil {
		return e, err
	}
	defer file.Close()
	data, err := io.ReadAll(io.LimitReader(file, 16385))
	if err != nil {
		return e, err
	}
	invalid := errors.New("invalid service enrollment")
	if len(data) > 16384 || !json.Valid(data) {
		return e, invalid
	}
	// Require the nine canonical fields exactly once, including revision zero.
	fields := map[string]any{"version": &e.Version, "enabled": &e.Enabled, "device": &e.Device,
		"revision": &e.Revision, "ownerSid": &e.OwnerSID, "hostCredential": &e.HostCredential,
		"deviceBoxKey": &e.DeviceBoxKey, "server": &e.Server, "pin": &e.Pin}
	decoder := json.NewDecoder(bytes.NewReader(data))
	if first, err := decoder.Token(); err != nil || first != json.Delim('{') {
		return e, invalid
	}
	for decoder.More() {
		field, err := decoder.Token()
		name, ok := field.(string)
		if err != nil || !ok || fields[name] == nil {
			return e, invalid
		}
		var raw json.RawMessage
		if decoder.Decode(&raw) != nil || string(raw) == "null" || json.Unmarshal(raw, fields[name]) != nil {
			return e, invalid
		}
		delete(fields, name)
	}
	if len(fields) != 0 || e.Version != 2 || !e.Enabled || !validateOwnerSID(e.OwnerSID) ||
		e.Revision < 0 || e.Revision > 0x7fffffff || len(e.Device) != 9 || strings.Trim(e.Device, "0123456789") != "" ||
		len(e.Server) > 512 || !strings.HasPrefix(e.Server, "https://") || len(e.Pin) != 64 {
		return e, invalid
	}
	for _, field := range []*string{&e.HostCredential, &e.DeviceBoxKey} {
		if len(*field) == 0 || len(*field) > 4096 || strings.ContainsAny(*field, "\r\n") {
			return unattendedEnrollment{}, invalid
		}
		blob, err := base64.StdEncoding.Strict().DecodeString(*field)
		if err != nil {
			return unattendedEnrollment{}, invalid
		}
		// unprotectLocal uses CryptUnprotectData with no entropy and
		// CRYPTPROTECT_UI_FORBIDDEN, matching service_state.hpp.
		plain, err := unprotectLocal(blob)
		if err != nil {
			return unattendedEnrollment{}, fmt.Errorf("unprotect service enrollment: %w", err)
		}
		*field = string(plain)
		clear(plain)
		if !validRoomID(*field) {
			return unattendedEnrollment{}, invalid
		}
	}
	return e, nil
}

var errHostRevoked = errors.New("unattended enrollment revoked")

func watchAgent(ctx context.Context, stop context.CancelCauseFunc, directory string) {
	tick := time.NewTicker(200 * time.Millisecond)
	defer tick.Stop()
	for {
		for _, marker := range []string{"revoked", "agent.stop"} {
			_, err := os.Stat(filepath.Join(directory, marker))
			if err == nil {
				if marker == "revoked" {
					stop(errHostRevoked)
				} else {
					stop(nil)
				}
				return
			}
			if !os.IsNotExist(err) {
				stop(err)
				return
			}
		}
		select {
		case <-ctx.Done():
			return
		case <-tick.C:
		}
	}
}

func (a *publicAgent) publishHostConfig(directory string, local net.Listener) error {
	path := filepath.Join(directory, "host.conf")
	tmp := path + ".tmp"
	data := []byte("http://" + local.Addr().String() + "\n" + a.localToken + "\npublic\n")
	defer clear(data)
	if err := os.WriteFile(tmp, data, 0600); err != nil {
		return err
	}
	return replacePrivateFile(tmp, path)
}

func runUnattendedAgent() error {
	root, err := unattendedRoot()
	if err != nil {
		return err
	}
	enrollment, err := loadUnattendedEnrollment(root)
	if err != nil {
		return err
	}
	dir := filepath.Join(root, "session")
	remote, err := newPinnedRemote(enrollmentConfig{Server: enrollment.Server, Pin: enrollment.Pin})
	if err != nil {
		return err
	}
	defer remote.client.CloseIdleConnections()
	ctx, stop := context.WithCancelCause(context.Background())
	defer stop(nil)
	remote.lifetime = ctx
	go watchAgent(ctx, stop, dir)
	agent := &publicAgent{remote: remote, pairKey: secret(), localToken: secret(), authVersion: 2,
		device: enrollment.Device, hostCredential: enrollment.HostCredential, revision: enrollment.Revision}
	endpoint, err := url.Parse(remote.config.Server)
	if err != nil {
		return err
	}
	port := endpoint.Port()
	if port == "" {
		port = "443"
	}
	agent.linkQuery = url.Values{"host": {endpoint.Hostname()}, "port": {port}, "pin": {remote.config.Pin}}
	renewNow := make(chan struct{}, 1)
	agent.roomLost = func() {
		select {
		case renewNow <- struct{}{}:
		default:
		}
	}
	discovery := &discoveryAgent{remote: remote, current: agent.link, roomLost: agent.roomLost, hostCredential: enrollment.HostCredential,
		profile: clientProfile{Device: enrollment.Device, Revision: enrollment.Revision, Vault: enrollment.DeviceBoxKey}}
	for attempts := 1; ; attempts++ {
		err = agent.register()
		if err == nil {
			break
		}
		var fatal agentFatal
		if errors.As(err, &fatal) {
			return errHostRevoked
		}
		if !discovery.wait(ctx, attempts) {
			return context.Cause(ctx)
		}
	}
	defer func() {
		// A service stop cancels outstanding HTTPS requests. Bound cleanup
		// separately so it fits inside W3's four-second job shutdown budget.
		cleanup, cancel := context.WithTimeout(context.Background(), 1500*time.Millisecond)
		defer cancel()
		client := *remote
		client.lifetime = cleanup
		current := agent.current()
		code, _, err := client.request("DELETE", agent.remotePathFor(current.Room, "/v1/unregister"), current.HostToken, "")
		if err != nil || (code != 204 && code != 404) {
			log.Printf("unattended room cleanup incomplete (status %d)", code)
		}
	}()
	local, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		return err
	}
	defer local.Close()
	server := &http.Server{Handler: agent.handler(), ReadHeaderTimeout: 5 * time.Second, ReadTimeout: 12 * time.Second, WriteTimeout: 15 * time.Second, IdleTimeout: 30 * time.Second, MaxHeaderBytes: 8192}
	defer server.Close()
	go func() { stop(server.Serve(local)) }()
	discovery.onPublished = func() error { return agent.publishHostConfig(dir, local) }
	publishing := make(chan struct{})
	go func() {
		defer close(publishing)
		if err := discovery.run(ctx); err != nil {
			var status registryStatus
			if errors.As(err, &status) && (status.code == 401 || status.code == 403) {
				err = errHostRevoked
			}
			stop(err)
		}
	}()
	ticker := time.NewTicker(20 * time.Second)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			<-publishing
			return context.Cause(ctx)
		case <-ticker.C:
		case <-renewNow:
		}
		if err = agent.renew(); err != nil {
			stop(errHostRevoked)
		}
	}
}

type helperStatus struct {
	OK               bool   `json:"ok"`
	Version          int    `json:"version"`
	Error            string `json:"error"`
	Installed        bool   `json:"serviceInstalled"`
	Running          bool   `json:"serviceRunning"`
	Enrolled         bool   `json:"enrolled"`
	Enabled          bool   `json:"unattendedEnabled"`
	Ready            bool   `json:"unattendedReady"`
	Phase            string `json:"hostPhase"`
	Device           string `json:"device"`
	Revision         int64  `json:"revision"`
	OwnerSID         string `json:"ownerSid"`
	CanEnroll        bool   `json:"canEnroll"`
	RecoveryRequired bool   `json:"recoveryRequired"`
}

var errHelperElevation = errors.New("首次启用无人值守需要以管理员身份运行已安装的 VeloDesk")
var errOtherEnrollment = errors.New("本机无人值守服务已绑定其他设备，请先在原账号中撤销")

func unattendedStatusFor(p clientProfile) map[string]any {
	state, err := helperExchange("status", nil)
	message := ""
	if err == nil && state.Enrolled && state.Device != p.Device {
		err = errOtherEnrollment
	}
	if err != nil {
		state.Enabled, state.Ready, state.Phase = false, false, "unavailable"
		message = err.Error()
	}
	return map[string]any{"unattendedEnabled": state.Enabled, "unattendedReady": state.Ready, "serviceInstalled": state.Installed,
		"serviceRunning": state.Running, "hostPhase": state.Phase, "hostError": message}
}

type remoteHostState struct {
	Device         string `json:"device"`
	HostCredential string `json:"hostCredential"`
	Revision       int64  `json:"revision"`
	Enabled        bool   `json:"enabled"`
	Ready          bool   `json:"ready"`
}

func (d *desktopBridge) provisionUnattended(p *clientProfile) error {
	if d.remote == nil || p.Token == "" || !validRoomID(p.Vault) {
		return errors.New("请先登录账号")
	}
	state, err := helperExchange("status", nil)
	if err != nil {
		return err
	}
	if state.Enrolled && state.Device != p.Device {
		return errOtherEnrollment
	}
	call := func(request registryRequest, output any) error {
		return registryCall(d.remote, p.Token, request, output)
	}
	var bound struct {
		Device   string `json:"device"`
		Token    string `json:"deviceToken"`
		Revision int64  `json:"revision"`
	}
	if err = call(registryRequest{Action: "bind", Name: p.Name, Device: p.Device, DeviceToken: p.DeviceToken}, &bound); err != nil {
		return err
	}
	p.Device, p.DeviceToken, p.Revision = bound.Device, bound.Token, bound.Revision
	// Persist the binding before the server can issue a one-time credential.
	if err = saveProfile(d.profilePath, *p); err != nil {
		return err
	}
	var current remoteHostState
	if err = call(registryRequest{Action: "host-status", Device: p.Device}, &current); err != nil {
		return err
	}
	if current.Enabled && state.Enrolled && state.Revision == current.Revision {
		if !state.Enabled {
			state, err = helperExchange("enable", nil)
			if err != nil {
				return err
			}
		}
		if !state.Enabled || state.Device != p.Device || state.Revision != current.Revision {
			return errors.New("无法确认无人值守启用状态")
		}
		p.Unattended = true
		return nil
	}
	if !helperCanEnroll(state) {
		return errHelperElevation
	}
	if current.Enabled {
		// Enrollment was lost or its revision was invalidated. Only the owner
		// with the original device binding can replace it on explicit enable.
		if err = call(registryRequest{Action: "host-disable", Device: p.Device, Revision: current.Revision}, &current); err != nil {
			return err
		}
	}
	var enabled remoteHostState
	if err = call(registryRequest{Action: "host-enable", Device: p.Device, DeviceToken: p.DeviceToken, Revision: current.Revision}, &enabled); err != nil {
		return err
	}
	if !enabled.Enabled || enabled.Device != p.Device || enabled.Revision != current.Revision || !validRoomID(enabled.HostCredential) {
		return errors.New("服务器未返回有效的无人值守凭据")
	}
	// The existing owner clients open this device box with the account's
	// encryption half. The login verifier and bearer never cross the pipe.
	state, err = helperExchange("enable", &unattendedEnrollment{Device: p.Device, Revision: enabled.Revision, Server: d.remote.config.Server,
		Pin: d.remote.config.Pin, HostCredential: enabled.HostCredential, DeviceBoxKey: p.Vault})
	if err != nil || !state.Enabled || state.Device != p.Device || state.Revision != enabled.Revision {
		rollback := call(registryRequest{Action: "host-disable", Device: p.Device, Revision: enabled.Revision}, &current)
		return errors.Join(errors.New("无人值守服务未确认启用"), err, rollback)
	}
	p.Revision, p.Unattended = enabled.Revision, true
	return nil
}

// syncLoginEnrollment gives an installed helper the same first-run behavior
// as the explicit unattended toggle. Portable clients have no helper and keep
// the ordinary attended-only flow. Errors are returned to the caller as a
// visible warning so a successful account login is never rolled back because
// enrollment or a remote status check was unavailable.
func (d *desktopBridge) syncLoginEnrollment(p *clientProfile) error {
	state, err := helperExchange("status", nil)
	if !state.Installed {
		return nil
	}
	if err != nil {
		return err
	}
	if state.Enrolled {
		if state.Device != "" && state.Device != p.Device {
			return errOtherEnrollment
		}
		p.Unattended = state.Enabled
		if state.Revision >= 0 {
			p.Revision = state.Revision
		}
		return nil
	}
	if err := d.provisionUnattended(p); err != nil {
		return err
	}
	return nil
}

func (d *desktopBridge) disableUnattended(p *clientProfile) error {
	if d.remote == nil || p.Device == "" || p.Token == "" {
		return errors.New("请先登录并绑定本机")
	}
	local, localErr := helperExchange("status", nil)
	var localSaveErr error
	if localErr == nil && local.Enrolled {
		if local.Device != p.Device {
			return errOtherEnrollment
		}
		if local.Enabled {
			local, localErr = helperExchange("disable", nil)
			if localErr == nil && local.Enabled {
				localErr = errors.New("无人值守服务未确认停用")
			}
		}
		if localErr == nil && !local.Enabled {
			// Commit the local off state before contacting the remote service.
			// A network outage must never make the UI report that the service is
			// still enabled after the helper has already disabled it.
			p.Unattended = false
			localSaveErr = saveProfile(d.profilePath, *p)
		}
	}
	// Even if the service is offline, revoke the remote credential and
	// outstanding tickets. Conversely a network outage must not undo a local stop.
	var state remoteHostState
	remoteErr := registryCall(d.remote, p.Token, registryRequest{Action: "host-status", Device: p.Device}, &state)
	if remoteErr == nil && state.Enabled {
		remoteErr = registryCall(d.remote, p.Token, registryRequest{Action: "host-disable", Device: p.Device, Revision: state.Revision}, &state)
	}
	if remoteErr == nil {
		p.Revision = state.Revision
	}
	if localSaveErr == nil && (localErr != nil || !local.Enrolled || !local.Enabled) {
		p.Unattended = false
		localSaveErr = saveProfile(d.profilePath, *p)
	}
	return errors.Join(localSaveErr, remoteErr, localErr)
}

func ownerForRequest(r *registry, request *http.Request) string {
	token, bearer := strings.CutPrefix(request.Header.Get("Authorization"), "Bearer ")
	if !bearer || token == "" {
		return ""
	}
	r.mu.Lock()
	defer r.mu.Unlock()
	return r.user(token)
}

func writeRegistryJSON(w http.ResponseWriter, value any) {
	w.Header().Set("Cache-Control", "no-store")
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(value)
}

func writeRegistryError(w http.ResponseWriter, code int, message string) {
	http.Error(w, message, code)
}

// handleUnattendedAction handles the new owner-only API before the legacy
// registry handler takes its mutex. Host credential bcrypt work is done using a
// copied hash and therefore never blocks the registry-wide lock.
func (r *registry) handleUnattendedAction(h *publicHub, w http.ResponseWriter, q *http.Request, in registryRequest) bool {
	switch in.Action {
	case "host-enable", "host-disable", "host-status", "owner-connect", "resume-connect":
	default:
		return false
	}
	if q.Method != http.MethodPost || q.URL.Path != "/v2/action" {
		writeRegistryError(w, http.StatusNotFound, "未知操作")
		return true
	}
	user := ownerForRequest(r, q)
	login := tokenHash(strings.TrimPrefix(q.Header.Get("Authorization"), "Bearer "))
	if user == "" {
		writeRegistryError(w, http.StatusUnauthorized, "请重新登录")
		return true
	}
	if strings.TrimSpace(in.Device) == "" {
		writeRegistryError(w, http.StatusBadRequest, "设备标识不能为空")
		return true
	}
	now := time.Now()
	switch in.Action {
	case "host-enable":
		// Snapshot only the fields needed by the expensive verifier.
		r.mu.Lock()
		d := r.disk.Devices[in.Device]
		if d == nil || d.Owner != user {
			r.mu.Unlock()
			writeRegistryError(w, http.StatusForbidden, "没有管理权限")
			return true
		}
		if in.Revision != d.Revision || !equalSecret(d.Secret, tokenHash(in.DeviceToken)) {
			r.mu.Unlock()
			writeRegistryError(w, http.StatusConflict, "授权已变更，请刷新后重试")
			return true
		}
		if d.HostEnabled && d.HostCredentialHash != "" {
			// Enabling an already enabled host is idempotent but never returns the
			// old credential. The caller must keep the original enrollment.dat.
			revision := d.Revision
			r.mu.Unlock()
			writeRegistryJSON(w, map[string]any{"device": in.Device, "hostCredential": "", "revision": revision, "enabled": true})
			return true
		}
		r.mu.Unlock()
		credential := secret()
		hash, err := bcrypt.GenerateFromPassword([]byte(credential), 12)
		if err != nil {
			writeRegistryError(w, http.StatusInternalServerError, "无法启用无人值守主机")
			return true
		}
		r.mu.Lock()
		d = r.disk.Devices[in.Device]
		if d == nil || d.Owner != user || d.HostEnabled || d.Revision != in.Revision || !equalSecret(d.Secret, tokenHash(in.DeviceToken)) || r.user(strings.TrimPrefix(q.Header.Get("Authorization"), "Bearer ")) != user {
			r.mu.Unlock()
			writeRegistryError(w, http.StatusConflict, "授权已变更，请重试")
			return true
		}
		before := *d
		d.HostCredentialHash = string(hash)
		d.HostEnabled = true
		if err = r.save(); err != nil {
			*d = before
			r.mu.Unlock()
			writeRegistryError(w, http.StatusInternalServerError, "保存失败，请重试")
			return true
		}
		r.invalidateDevice(h, d.ID)
		revision := d.Revision
		r.mu.Unlock()
		writeRegistryJSON(w, map[string]any{"device": in.Device, "hostCredential": credential, "revision": revision, "enabled": true})
		return true
	case "host-disable":
		r.mu.Lock()
		d := r.disk.Devices[in.Device]
		if d == nil {
			r.mu.Unlock()
			writeRegistryError(w, http.StatusNotFound, "设备不存在")
			return true
		}
		if d.Owner != user {
			r.mu.Unlock()
			writeRegistryError(w, http.StatusForbidden, "没有管理权限")
			return true
		}
		if in.Revision != d.Revision {
			r.mu.Unlock()
			writeRegistryError(w, http.StatusConflict, "授权已变更，请刷新后重试")
			return true
		}
		before := *d
		d.HostEnabled = false
		d.HostCredentialHash = ""
		d.Revision++
		if err := r.save(); err != nil {
			*d = before
			r.mu.Unlock()
			writeRegistryError(w, http.StatusInternalServerError, "保存失败，请重试")
			return true
		}
		revision := d.Revision
		r.invalidateDevice(h, d.ID)
		r.mu.Unlock()
		writeRegistryJSON(w, map[string]any{"ok": true, "revision": revision, "enabled": false})
		return true
	case "host-status":
		r.mu.Lock()
		d := r.disk.Devices[in.Device]
		if d == nil {
			r.mu.Unlock()
			writeRegistryError(w, http.StatusNotFound, "设备不存在")
			return true
		}
		if d.Owner != user {
			r.mu.Unlock()
			writeRegistryError(w, http.StatusForbidden, "没有管理权限")
			return true
		}
		ready := false
		if d.HostEnabled {
			p := r.online[d.ID]
			ready = p.liveRoom(h, d, now.Unix()) != nil
		}
		out := map[string]any{"enabled": d.HostEnabled, "ready": ready, "revision": d.Revision, "lastSeen": lastSeenOf(d, r.online[d.ID])}
		r.mu.Unlock()
		writeRegistryJSON(w, out)
		return true
	case "owner-connect":
		return r.ownerConnect(h, w, in.Device, user, login)
	case "resume-connect":
		return r.resumeConnect(h, w, in.Device, in.SessionID, user, login)
	}
	return true
}

func (r *registry) ownerConnect(h *publicHub, w http.ResponseWriter, device, user, login string) bool {
	r.mu.Lock()
	now := time.Now()
	if l := r.disk.Logins[login]; l.User != user || l.Expires <= now.Unix() {
		r.mu.Unlock()
		writeRegistryError(w, http.StatusUnauthorized, "请重新登录")
		return true
	}
	d := r.disk.Devices[device]
	if d == nil {
		r.mu.Unlock()
		writeRegistryError(w, http.StatusNotFound, "设备不存在")
		return true
	}
	if d.Owner != user {
		r.mu.Unlock()
		writeRegistryError(w, http.StatusForbidden, "没有管理权限")
		return true
	}
	p := r.online[device]
	room := p.liveRoom(h, d, now.Unix())
	if room == nil || p.Box == "" {
		r.mu.Unlock()
		writeRegistryError(w, http.StatusNotFound, "无人值守主机当前不在线")
		return true
	}
	if room.authVersion < 2 {
		strict, err := authV2Rollout()
		if err != nil || strict {
			r.mu.Unlock()
			writeRegistryError(w, http.StatusForbidden, "需要受保护的共享会话")
			return true
		}
		out := map[string]any{"device": d.ID, "name": d.Name, "box": p.Box, "revision": d.Revision}
		r.mu.Unlock()
		writeRegistryJSON(w, out)
		return true
	}
	ticket, expires, err := r.issueAdmissionLocked(device, p.Room, d.Revision, "owner", login)
	if err != nil {
		r.mu.Unlock()
		writeRegistryError(w, http.StatusInternalServerError, "无法创建连接准入")
		return true
	}
	ice := h.iceConfigFor(p.Room, "client", true)
	out := map[string]any{"device": d.ID, "name": d.Name, "box": p.Box, "accessTicket": ticket, "expiresAt": expires, "revision": d.Revision, "ice": ice}
	r.mu.Unlock()
	writeRegistryJSON(w, out)
	return true
}

func (r *registry) resumeConnect(h *publicHub, w http.ResponseWriter, device, sessionID, user, login string) bool {
	r.mu.Lock()
	d := r.disk.Devices[device]
	if d == nil || d.Owner != user {
		r.mu.Unlock()
		writeRegistryError(w, http.StatusForbidden, "没有管理权限")
		return true
	}
	now := time.Now()
	var prior *admissionRecord
	for _, a := range r.admissions {
		if a != nil && a.Device == device && a.AuthType == "owner" && a.Origin == login &&
			a.ownsExchange(sessionID) && a.live(now) && r.principalValidLocked(a, now) {
			prior = a
			break
		}
	}
	if prior == nil || !d.HostEnabled {
		r.mu.Unlock()
		writeRegistryError(w, http.StatusUnauthorized, "连接会话已失效")
		return true
	}
	p := r.online[device]
	room := p.liveRoom(h, d, now.Unix())
	if room == nil || p.Room != prior.Room {
		r.mu.Unlock()
		writeRegistryError(w, http.StatusNotFound, "无人值守主机当前不在线")
		return true
	}
	if prior.broker == nil || prior.broker != room.broker {
		r.mu.Unlock()
		writeRegistryError(w, http.StatusUnauthorized, "连接会话已失效")
		return true
	}
	ticket, expires, err := r.resumeAdmissionLocked(prior)
	if err != nil {
		r.mu.Unlock()
		writeRegistryError(w, http.StatusInternalServerError, "无法创建连接准入")
		return true
	}
	out := map[string]any{"accessTicket": ticket, "expiresAt": expires, "revision": d.Revision, "ice": h.iceConfigFor(p.Room, "client", true)}
	r.mu.Unlock()
	writeRegistryJSON(w, out)
	return true
}

func (r *registry) verifyHostCredential(device, credential string, revision int64) bool {
	if !validRoomID(credential) {
		return false
	}
	r.mu.Lock()
	d := r.disk.Devices[device]
	if d == nil || !d.HostEnabled || d.Revision != revision || d.HostCredentialHash == "" {
		r.mu.Unlock()
		return false
	}
	hash := append([]byte(nil), []byte(d.HostCredentialHash)...)
	r.mu.Unlock()
	return bcrypt.CompareHashAndPassword(hash, []byte(credential)) == nil
}

func (r *registry) hostRegistrationCurrentLocked(device string, revision int64) bool {
	d := r.disk.Devices[device]
	return d != nil && d.HostEnabled && d.Revision == revision
}

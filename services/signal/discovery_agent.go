package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"time"
)

func registryCall(remote *pinnedRemote, token string, request any, reply any) error {
	b, e := json.Marshal(request)
	if e != nil {
		return e
	}
	status, body, e := remote.request("POST", "/v2/action", token, string(b))
	if e != nil {
		return errors.New("无法连接设备服务")
	}
	if status != 200 {
		return registryStatus{status, body}
	}
	return json.Unmarshal([]byte(body), reply)
}

// registryStatus is a non-200 reply from the device service.
type registryStatus struct {
	code int
	body string
}

func (e registryStatus) Error() string {
	return fmt.Sprintf("%s (%d)", strings.TrimSpace(e.body), e.code)
}

// credentialRejected reports replies that will not change by retrying: the login or the
// device credential was revoked or is malformed. Network errors, 5xx, 429 and 409 are
// transient for a sharing PC and must not end sharing.
func credentialRejected(e error) bool {
	var status registryStatus
	return errors.As(e, &status) && (status.code == 400 || status.code == 401 || status.code == 403)
}

type discoveryAgent struct {
	remote                 *pinnedRemote
	profile                clientProfile
	profilePath, directory string
	current                func() (link, room string)
	roomLost               func()
	// Service enrollment never binds, logs in, or writes a desktop profile.
	hostCredential                                   string
	onPublished                                      func() error
	retry                                            time.Duration // first retry delay after a transient failure (tests shorten it)
	cachedLink, cachedCode, cachedGuest, cachedOwner string
	cachedBoxes                                      map[string]string
	cachedGrantKeys                                  map[string]string
}

// wait sleeps for a retry delay that doubles up to 30 s; false when ctx ended.
func (a *discoveryAgent) wait(ctx context.Context, failures int) bool {
	delay := a.retry
	if delay <= 0 {
		delay = 3 * time.Second
	}
	for i := 1; i < failures && delay < 30*time.Second; i++ {
		delay *= 2
	}
	if delay > 30*time.Second {
		delay = 30 * time.Second
	}
	select {
	case <-ctx.Done():
		return false
	case <-time.After(delay):
		return true
	}
}

func (a *discoveryAgent) run(ctx context.Context) error {
	auth := a.remote.config.EnrollmentToken
	if a.profile.Token != "" {
		auth = a.profile.Token
	}
	var bound struct {
		Device   string `json:"device"`
		Token    string `json:"deviceToken"`
		Revision int64  `json:"revision"`
	}
	bind := func() error {
		for failures := 1; ; failures++ {
			e := registryCall(a.remote, auth, registryRequest{Action: "bind", Device: a.profile.Device, DeviceToken: a.profile.DeviceToken, Name: a.profile.Name}, &bound)
			if e == nil {
				break
			}
			if credentialRejected(e) {
				return e
			}
			fmt.Println("DEVICE_BIND retry:", e)
			if !a.wait(ctx, failures) {
				return ctx.Err()
			}
		}
		a.profile.Device = bound.Device
		a.profile.DeviceToken = bound.Token
		a.profile.Revision = bound.Revision
		return saveProfile(a.profilePath, a.profile)
	}
	if a.hostCredential == "" {
		if e := bind(); e != nil {
			if ctx.Err() != nil {
				return nil
			}
			return e
		}
	}
	publishToken, authVersion := a.profile.DeviceToken, 0
	if a.hostCredential != "" {
		publishToken, authVersion = a.hostCredential, 2
	}
	var code, salt, gkey string
	var e error
	var expires int64
	grantKeys := map[string]string{}
	failures := 0
	for {
		if ctx.Err() != nil {
			return nil
		}
		link, room := a.current()
		if code == "" || time.Now().Unix() >= expires {
			code = digits(6)
			salt = tokenHash(secret())
			gkey, e = guestKey(code, salt)
			if e != nil {
				return e
			}
			expires = time.Now().Add(10 * time.Minute).Unix()
		}
		if link != a.cachedLink || code != a.cachedCode || a.cachedGuest == "" {
			a.cachedGuest, e = sealBox(gkey, link)
			if e != nil {
				return e
			}
			a.cachedOwner = ""
			if a.profile.Vault != "" {
				a.cachedOwner, e = sealBox(a.profile.Vault, link)
				if e != nil {
					return e
				}
			}
			a.cachedLink = link
			a.cachedCode = code
			a.cachedGrantKeys = nil
			a.cachedBoxes = nil
		}
		boxes := a.cachedBoxes
		grantSetChanged := boxes == nil || len(a.cachedGrantKeys) != len(grantKeys)
		if !grantSetChanged {
			for id, key := range grantKeys {
				if a.cachedGrantKeys[id] != key {
					grantSetChanged = true
					break
				}
			}
		}
		if grantSetChanged {
			boxes = map[string]string{}
			for id, key := range grantKeys {
				box, sealErr := sealBox(key, link)
				if sealErr != nil {
					return sealErr
				}
				boxes[id] = box
			}
			a.cachedBoxes = boxes
			a.cachedGrantKeys = map[string]string{}
			for id, key := range grantKeys {
				a.cachedGrantKeys[id] = key
			}
		}
		guest, owner := a.cachedGuest, a.cachedOwner
		var state struct {
			Revision int64 `json:"revision"`
			Used     bool  `json:"used"`
			Grants   []struct {
				ID  string `json:"id"`
				Key string `json:"key"`
			} `json:"grants"`
		}
		if e = registryCall(a.remote, publishToken, registryRequest{Action: "publish", AuthVersion: authVersion, Device: a.profile.Device, Revision: a.profile.Revision, Box: owner, GuestBox: guest, Salt: salt, Proof: tokenHash(salt + code), CodeUntil: expires, Room: room, GrantBoxes: boxes}, &state); e != nil {
			if credentialRejected(e) {
				return e
			}
			failures++
			fmt.Println("DEVICE_PUBLISH retry:", e)
			var status registryStatus
			if errors.As(e, &status) && status.code == 409 {
				// The room was forgotten (server restart, sleep) or the grants changed.
				if a.roomLost != nil {
					a.roomLost()
				}
				if !a.wait(ctx, failures) {
					return nil
				}
				if a.hostCredential != "" {
					continue
				}
				if e = bind(); e != nil {
					if ctx.Err() != nil {
						return nil
					}
					return e
				}
				continue
			}
			if !a.wait(ctx, failures) {
				return nil
			}
			continue
		}
		failures = 0
		grantKeys = map[string]string{}
		for _, g := range state.Grants {
			grantKeys[g.ID] = g.Key
		}
		if a.onPublished != nil {
			if e = a.onPublished(); e != nil {
				return e
			}
			a.onPublished = nil
		}
		if a.hostCredential == "" {
			endpoint, _ := url.Parse(a.remote.config.Server)
			qr := "rdpplus://device?" + url.Values{"host": {endpoint.Hostname()}, "port": {endpoint.Port()}, "pin": {a.remote.config.Pin}, "device": {a.profile.Device}, "code": {code}}.Encode()
			info, _ := json.Marshal(map[string]any{"device": a.profile.Device, "code": code, "expires": expires, "qr": qr, "name": a.profile.Name})
			path := filepath.Join(a.directory, "sharing.json")
			if e = os.WriteFile(path+".new", info, 0600); e != nil {
				return e
			}
			if e = replacePrivateFile(path+".new", path); e != nil {
				return e
			}
		}
		if state.Used {
			code = ""
		}
		select {
		case <-ctx.Done():
			return nil
		case <-time.After(3 * time.Second):
		}
	}
}

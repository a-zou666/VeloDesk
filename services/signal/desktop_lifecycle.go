package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"time"
)

func (d *desktopBridge) shouldExit(now time.Time) bool {
	if d.exiting {
		return true
	}
	if d.trayManaged {
		return d.parentAlive != nil && !d.parentAlive()
	}
	return now.Sub(d.lastSeen) > 120*time.Second || (!d.closingAt.IsZero() && now.Sub(d.closingAt) > 3*time.Second)
}

// The installer uses this new helper even when replacing an older release.
// It never kills by executable name or edits installed account/configuration files.
func shutdownDesktop(directory string) error {
	directory, e := filepath.Abs(directory)
	if e != nil {
		return e
	}
	if unlock, err := lockDesktop(directory); err == nil {
		unlock()
		return nil
	}
	b, e := os.ReadFile(filepath.Join(directory, "window.json"))
	if e != nil {
		return errors.New("无法联系正在运行的 RDPPlus，请先从托盘退出")
	}
	var state struct {
		URL string `json:"url"`
	}
	if json.Unmarshal(b, &state) != nil {
		return errors.New("客户端状态无效")
	}
	u, e := url.Parse(state.URL)
	if e != nil || u.Scheme != "http" || u.Hostname() != "127.0.0.1" || u.Port() == "" || u.User != nil || u.RawQuery != "" || u.Path != "/" || !capabilityPattern.MatchString(u.Fragment) {
		return errors.New("客户端地址无效")
	}
	origin := "http://" + u.Host
	client := &http.Client{Timeout: 25 * time.Second, CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}
	call := func(action string) bool {
		request, _ := http.NewRequest("POST", origin+"/api", bytes.NewBufferString(`{"action":"`+action+`"}`))
		request.Header.Set("Origin", origin)
		request.Header.Set("Authorization", "Bearer "+u.Fragment)
		request.Header.Set("Content-Type", "application/json")
		response, err := client.Do(request)
		if err != nil {
			return false
		}
		defer response.Body.Close()
		io.Copy(io.Discard, io.LimitReader(response.Body, 4096))
		return response.StatusCode == 200
	}
	legacy := !call("shutdown")
	if legacy {
		call("window-closed")
	}
	retry := time.Now().Add(4 * time.Second)
	for deadline := time.Now().Add(30 * time.Second); time.Now().Before(deadline); {
		if unlock, err := lockDesktop(directory); err == nil {
			unlock()
			return nil
		}
		// Older pages poll every five seconds and can cancel their close timer.
		// Four-second retries eventually leave the required three-second quiet interval.
		if legacy && time.Now().After(retry) {
			call("window-closed")
			retry = time.Now().Add(4 * time.Second)
		}
		time.Sleep(100 * time.Millisecond)
	}
	return errors.New("RDPPlus 尚未退出；请先关闭窗口或从托盘退出，然后重试安装")
}

// Read-only installer gate. It never sends shutdown/window-closed or writes profile data.
func ensureDesktopStopped(directory string) error {
	directory, e := filepath.Abs(directory)
	if e != nil {
		return e
	}
	unlock, e := lockDesktop(directory)
	if e != nil {
		return errors.New("RDPPlus 仍在运行，请先确认没有正在被控的会话，再从托盘退出")
	}
	unlock()
	return nil
}

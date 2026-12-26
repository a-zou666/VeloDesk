//go:build windows

package main

import (
	"encoding/json"
	"errors"
	"fmt"
	"path/filepath"
	"runtime"
	"time"

	"golang.org/x/sys/windows"
	"golang.org/x/sys/windows/svc"
	"golang.org/x/sys/windows/svc/mgr"
)

const helperPipe = `\\.\pipe\RDPPlus-Helper`
const helperService = "RDPPlusHelper"

func unattendedRoot() (string, error) {
	user, err := windows.GetCurrentProcessToken().GetTokenUser()
	if err != nil {
		return "", err
	}
	if !user.User.Sid.IsWellKnown(windows.WinLocalSystemSid) {
		return "", errors.New("unattended agent requires LocalSystem")
	}
	root, err := windows.KnownFolderPath(windows.FOLDERID_ProgramData, 0)
	if err != nil {
		return "", err
	}
	return filepath.Join(root, "VeloDesk", "Host"), nil
}

// Enrollment is allowed to an elevated administrator or to the installed
// management client belonging to the current interactive console owner when
// the helper explicitly reports canEnroll=true for first-time enrollment.
func helperCanEnroll(state helperStatus) bool {
	if windows.GetCurrentProcessToken().IsElevated() {
		return true
	}
	if !state.Installed || state.Enrolled || !state.CanEnroll {
		return false
	}
	var session uint32
	if err := windows.ProcessIdToSessionId(windows.GetCurrentProcessId(), &session); err != nil {
		return false
	}
	console := windows.WTSGetActiveConsoleSessionId()
	return console != 0xffffffff && session == console
}

func validateOwnerSID(value string) bool {
	sid, err := windows.StringToSid(value)
	return err == nil && sid.String() == value
}

func helperQuery() (svc.Status, error) {
	scm, err := windows.OpenSCManager(nil, nil, windows.SC_MANAGER_CONNECT)
	if err != nil {
		return svc.Status{}, err
	}
	defer windows.CloseServiceHandle(scm)
	name, err := windows.UTF16PtrFromString(helperService)
	if err != nil {
		return svc.Status{}, err
	}
	handle, err := windows.OpenService(scm, name, windows.SERVICE_QUERY_STATUS)
	if err != nil {
		return svc.Status{}, err
	}
	service := mgr.Service{Handle: handle}
	defer service.Close()
	return service.Query()
}

func connectHelper(expected uint32) (windows.Handle, error) {
	name, err := windows.UTF16PtrFromString(helperPipe)
	if err != nil {
		return 0, err
	}
	// FILE_GENERIC_WRITE would grant FILE_CREATE_PIPE_INSTANCE. Match
	// system_relay.hpp exactly, including the identification-only token.
	const access = windows.FILE_GENERIC_READ | windows.FILE_WRITE_DATA
	const flags = windows.SECURITY_SQOS_PRESENT | windows.SECURITY_IDENTIFICATION | windows.FILE_FLAG_OVERLAPPED
	deadline := time.Now().Add(1500 * time.Millisecond)
	for {
		pipe, err := windows.CreateFile(name, access, 0, nil, windows.OPEN_EXISTING, flags, 0)
		if errors.Is(err, windows.ERROR_PIPE_BUSY) && time.Now().Before(deadline) {
			time.Sleep(25 * time.Millisecond)
			continue
		}
		if err != nil {
			return 0, err
		}
		var pid uint32
		err = windows.GetNamedPipeServerProcessId(pipe, &pid)
		if err == nil && pid != 0 && pid == expected {
			var state svc.Status
			state, err = helperQuery()
			if err == nil && state.State == svc.Running && state.ProcessId == pid {
				return pipe, nil
			}
		}
		windows.CloseHandle(pipe)
		if err != nil {
			return 0, err
		}
		return 0, errors.New("无人值守服务身份校验失败")
	}
}

// One message per operation. Drain cancelled I/O before releasing the buffer.
func helperIO(pipe windows.Handle, data []byte, write bool) (uint32, error) {
	event, err := windows.CreateEvent(nil, 1, 0, nil)
	if err != nil {
		return 0, err
	}
	defer windows.CloseHandle(event)
	defer runtime.KeepAlive(data)
	op := windows.Overlapped{HEvent: event}
	var n uint32
	if write {
		err = windows.WriteFile(pipe, data, &n, &op)
	} else {
		err = windows.ReadFile(pipe, data, &n, &op)
	}
	if err == nil {
		err = windows.GetOverlappedResult(pipe, &op, &n, false)
		return n, err
	}
	if !errors.Is(err, windows.ERROR_IO_PENDING) {
		return 0, err
	}
	state, waitErr := windows.WaitForSingleObject(event, 10000)
	if waitErr != nil || state != windows.WAIT_OBJECT_0 {
		cancelErr := windows.CancelIoEx(pipe, &op)
		drainErr := windows.GetOverlappedResult(pipe, &op, &n, true)
		return 0, errors.Join(errors.New("无人值守服务等待失败或超时"), waitErr, cancelErr, drainErr)
	}
	err = windows.GetOverlappedResult(pipe, &op, &n, false)
	return n, err
}

func helperExchange(action string, enrollment *unattendedEnrollment) (helperStatus, error) {
	var result helperStatus
	state, err := helperQuery()
	if err != nil {
		if errors.Is(err, windows.ERROR_SERVICE_DOES_NOT_EXIST) {
			return result, errors.New("请先安装无人值守服务")
		}
		return result, err
	}
	result.Installed = true
	result.Running = state.State == svc.Running && state.ProcessId != 0
	if !result.Running {
		return result, errors.New("无人值守服务未运行")
	}
	pipe, err := connectHelper(state.ProcessId)
	if err != nil {
		if errors.Is(err, windows.ERROR_ACCESS_DENIED) {
			return result, errHelperElevation
		}
		return result, err
	}
	defer windows.CloseHandle(pipe)
	payload := map[string]any{"action": action}
	if enrollment != nil {
		if action != "enable" {
			return result, errors.New("invalid enrollment action")
		}
		payload["device"], payload["revision"] = enrollment.Device, enrollment.Revision
		payload["server"], payload["pin"] = enrollment.Server, enrollment.Pin
		payload["hostCredential"], payload["deviceBoxKey"] = enrollment.HostCredential, enrollment.DeviceBoxKey
	}
	body, err := json.Marshal(payload)
	if err != nil {
		return result, err
	}
	defer clear(body)
	if len(body) > 16384 {
		return result, errors.New("enrollment too large")
	}
	n, err := helperIO(pipe, body, true)
	if err != nil || int(n) != len(body) {
		return result, errors.Join(errors.New("无人值守服务请求未完整发送"), err)
	}
	reply := make([]byte, 4096)
	n, err = helperIO(pipe, reply, false)
	if err != nil {
		return result, fmt.Errorf("无法确认无人值守操作结果: %w", err)
	}
	var status helperStatus
	if json.Unmarshal(reply[:n], &status) != nil {
		return result, errors.New("无法解析无人值守服务响应")
	}
	if status.Error == "elevation_required" {
		return result, errHelperElevation
	}
	if !status.OK || status.Version != 2 || !status.Running || !status.Installed || status.Error != "" {
		return result, fmt.Errorf("无人值守服务拒绝操作 (%s)", status.Error)
	}
	return status, nil
}

//go:build windows

package main

import (
	"errors"
	"fmt"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"syscall"
	"unsafe"

	"golang.org/x/sys/windows"
)

type shellExecuteInfo struct {
	Size, Mask                        uint32
	Window                            windows.Handle
	Verb, File, Parameters, Directory *uint16
	Show                              int32
	Instance                          windows.Handle
	IDList                            uintptr
	Class                             *uint16
	ClassKey                          windows.Handle
	HotKey                            uint32
	Icon, Process                     windows.Handle
}

func adminHostArguments(directory string, parent int) string {
	args := []string{filepath.Join(directory, "host.conf"), "--managed-parent", strconv.Itoa(parent)}
	for i := range args {
		args[i] = windows.EscapeArg(args[i])
	}
	return strings.Join(args, " ")
}

// Only the media/input host requests elevation. The account UI and network
// bridge stay at their original integrity level. Windows supplies the consent UI.
var launchAdminHost = func(path, directory string, parent int) (*managedChild, error) {
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	if err := windows.CoInitializeEx(0, windows.COINIT_APARTMENTTHREADED); err != nil && err != syscall.Errno(1) {
		return nil, err
	}
	defer windows.CoUninitialize()
	verb, _ := windows.UTF16PtrFromString("runas")
	file, err := windows.UTF16PtrFromString(path)
	if err != nil {
		return nil, err
	}
	args, err := windows.UTF16PtrFromString(adminHostArguments(directory, parent))
	if err != nil {
		return nil, err
	}
	dir, err := windows.UTF16PtrFromString(filepath.Dir(path))
	if err != nil {
		return nil, err
	}
	info := shellExecuteInfo{Mask: 0x40 | 0x100 | 0x400, Verb: verb, File: file, Parameters: args, Directory: dir, Show: windows.SW_HIDE}
	info.Size = uint32(unsafe.Sizeof(info))
	ok, _, callErr := windows.NewLazySystemDLL("shell32.dll").NewProc("ShellExecuteExW").Call(uintptr(unsafe.Pointer(&info)))
	runtime.KeepAlive(file)
	runtime.KeepAlive(args)
	runtime.KeepAlive(dir)
	runtime.KeepAlive(verb)
	if ok == 0 {
		if errors.Is(callErr, windows.ERROR_CANCELLED) {
			return nil, errors.New("未启用管理员控制；可取消勾选后普通共享")
		}
		return nil, fmt.Errorf("管理员控制启动失败：%w", callErr)
	}
	if info.Process == 0 {
		return nil, errors.New("无法跟踪管理员被控进程")
	}
	child := &managedChild{done: make(chan struct{})}
	go func() {
		windows.WaitForSingleObject(info.Process, windows.INFINITE)
		windows.CloseHandle(info.Process)
		close(child.done)
	}()
	return child, nil
}

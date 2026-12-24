//go:build windows

package main

import (
	"errors"
	"golang.org/x/sys/windows"
	"runtime"
	"time"
	"unicode/utf16"
	"unsafe"
)

var clipboardUser32 = windows.NewLazySystemDLL("user32.dll")
var clipboardKernel32 = windows.NewLazySystemDLL("kernel32.dll")
var clipboardBusy = errors.New("剪贴板暂不可用")
var clipboardHasFilesErr = errors.New("剪贴板包含文件，已跳过同步")

const (
	cfUnicodeText = 13
	cfHDrop       = 15
)

func clipboardHasFiles() bool {
	isAvail := clipboardUser32.NewProc("IsClipboardFormatAvailable")
	if ok, _, _ := isAvail.Call(cfHDrop); ok != 0 {
		return true
	}
	regFmt := clipboardUser32.NewProc("RegisterClipboardFormatW")
	for _, name := range []string{"Shell IDList Array", "FileGroupDescriptorW", "FileGroupDescriptor", "FileNameW", "FileName"} {
		ptr, err := windows.UTF16PtrFromString(name)
		if err != nil {
			continue
		}
		fmtID, _, _ := regFmt.Call(uintptr(unsafe.Pointer(ptr)))
		if fmtID != 0 {
			if ok, _, _ := isAvail.Call(fmtID); ok != 0 {
				return true
			}
		}
	}
	return false
}

func openClipboardRetry(owner uintptr) bool {
	open := clipboardUser32.NewProc("OpenClipboard")
	for i := 0; i < 6; i++ {
		if ok, _, _ := open.Call(owner); ok != 0 {
			return true
		}
		if i < 5 {
			time.Sleep(5 * time.Millisecond)
		}
	}
	return false
}

func readClipboard() (string, error) {
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	if !openClipboardRetry(0) {
		return "", clipboardBusy
	}
	defer clipboardUser32.NewProc("CloseClipboard").Call()
	if clipboardHasFiles() {
		return "", clipboardHasFilesErr
	}
	data, _, _ := clipboardUser32.NewProc("GetClipboardData").Call(cfUnicodeText)
	if data == 0 {
		return "", clipboardBusy
	}
	size, _, _ := clipboardKernel32.NewProc("GlobalSize").Call(data)
	ptr, _, _ := clipboardKernel32.NewProc("GlobalLock").Call(data)
	if ptr == 0 {
		return "", clipboardBusy
	}
	defer clipboardKernel32.NewProc("GlobalUnlock").Call(data)
	n := min(size/2, 32769)
	if n == 0 {
		return "", clipboardBusy
	}
	units := make([]uint16, n)
	var copied uintptr
	// Copy from our own locked Win32 allocation without constructing a Go
	// pointer from a stored uintptr (which the GC cannot track).
	if e := windows.ReadProcessMemory(windows.CurrentProcess(), ptr, (*byte)(unsafe.Pointer(&units[0])), n*2, &copied); e != nil || copied != n*2 {
		return "", clipboardBusy
	}
	for i, u := range units {
		if u == 0 {
			text := string(utf16.Decode(units[:i]))
			if validClipboard(text) {
				return text, nil
			}
			break
		}
	}
	return "", errors.New("剪贴板只支持 32K 以内文字")
}

func writeClipboard(text string) error {
	if !validClipboard(text) {
		return errors.New("剪贴板文字无效")
	}
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	cls, _ := windows.UTF16PtrFromString("STATIC")
	owner, _, _ := clipboardUser32.NewProc("CreateWindowExW").Call(0, uintptr(unsafe.Pointer(cls)), 0, 0, 0, 0, 0, 0, ^uintptr(2), 0, 0, 0)
	if owner == 0 {
		return clipboardBusy
	}
	defer clipboardUser32.NewProc("DestroyWindow").Call(owner)
	if !openClipboardRetry(owner) {
		return clipboardBusy
	}
	defer clipboardUser32.NewProc("CloseClipboard").Call()
	ok, _, _ := clipboardUser32.NewProc("EmptyClipboard").Call()
	if ok == 0 {
		return clipboardBusy
	}
	if text == "" {
		return nil
	}
	units := append(utf16.Encode([]rune(text)), 0)
	memory, _, _ := clipboardKernel32.NewProc("GlobalAlloc").Call(2, uintptr(len(units)*2))
	if memory == 0 {
		return clipboardBusy
	}
	transferred := false
	defer func() {
		if !transferred {
			clipboardKernel32.NewProc("GlobalFree").Call(memory)
		}
	}()
	ptr, _, _ := clipboardKernel32.NewProc("GlobalLock").Call(memory)
	if ptr == 0 {
		return clipboardBusy
	}
	var copied uintptr
	e := windows.WriteProcessMemory(windows.CurrentProcess(), ptr, (*byte)(unsafe.Pointer(&units[0])), uintptr(len(units)*2), &copied)
	clipboardKernel32.NewProc("GlobalUnlock").Call(memory)
	if e != nil || copied != uintptr(len(units)*2) {
		return clipboardBusy
	}
	ok, _, _ = clipboardUser32.NewProc("SetClipboardData").Call(cfUnicodeText, memory)
	if ok == 0 {
		return clipboardBusy
	}
	transferred = true
	return nil
}

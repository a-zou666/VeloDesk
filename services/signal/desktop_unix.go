//go:build !windows

package main

import (
	"errors"
	"os/exec"
)

func hideChild(cmd *exec.Cmd)                      {}
func lockDesktop(directory string) (func(), error) { return func() {}, nil }
func watchSignalParent()                           {}
func desktopParent() (func() bool, func())         { return func() bool { return true }, func() {} }
func openDesktopWindow(address, profile string) error {
	return errors.New("desktop client requires Windows")
}

var launchAdminHost = func(path, directory string, parent int) (*managedChild, error) {
	return nil, errors.New("管理员控制仅支持 Windows")
}

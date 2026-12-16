//go:build windows

package main

import (
	"fmt"
	"golang.org/x/sys/windows"
	"runtime"
)

func diagnosticDeviceName() string {
	version := windows.RtlGetVersion()
	return fmt.Sprintf("Windows %d.%d.%d %s", version.MajorVersion, version.MinorVersion, version.BuildNumber, runtime.GOARCH)
}

//go:build !windows

package main

import "runtime"

func diagnosticDeviceName() string { return runtime.GOOS + " " + runtime.GOARCH }

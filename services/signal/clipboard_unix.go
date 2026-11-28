//go:build !windows

package main

import "errors"

func readClipboard() (string, error) { return "", errors.New("Windows only") }
func writeClipboard(string) error    { return errors.New("Windows only") }

//go:build !windows

package main

import "os"

func protectDirectory(path string) error { return os.Chmod(path, 0700) }

func replacePrivateFile(from, to string) error    { return os.Rename(from, to) }
func protectLocal(bytes []byte) ([]byte, error)   { return bytes, nil }
func unprotectLocal(bytes []byte) ([]byte, error) { return bytes, nil }

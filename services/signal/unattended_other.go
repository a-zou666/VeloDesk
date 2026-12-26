//go:build !windows

package main

import "errors"

var errHelperUnavailable = errors.New("无人值守主机仅支持 Windows 安装版")

func unattendedRoot() (string, error)   { return "", errHelperUnavailable }
func helperCanEnroll(helperStatus) bool { return false }
func validateOwnerSID(string) bool      { return false }
func helperExchange(string, *unattendedEnrollment) (helperStatus, error) {
	return helperStatus{}, errHelperUnavailable
}

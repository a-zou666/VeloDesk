package main

import (
	"regexp"
	"strings"
)

var controllerLine = regexp.MustCompile(`(?m)^(\d\d:\d\d:\d\d)\.\d{3} CLIENT kind=(android|browser|windows)[^\r\n]*$`)

// Host already emits a timestamp and the announced client kind. Only those
// presentation fields leave the bridge; never expose the raw log to the page.
func controllerPresentation(log string) map[string]string {
	matches := controllerLine.FindAllStringSubmatch(log, -1)
	if len(matches) == 0 {
		return map[string]string{"kind": "远程设备", "since": ""}
	}
	m := matches[len(matches)-1]
	kinds := map[string]string{"android": "Android 设备", "browser": "浏览器", "windows": "Windows 设备"}
	return map[string]string{"kind": kinds[strings.TrimSpace(m[2])], "since": m[1]}
}

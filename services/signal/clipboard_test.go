package main

import (
	"strings"
	"testing"
)

func TestClipboardSessionGate(t *testing.T) {
	d := &desktopBridge{syntheticClipboard: true, viewers: map[string]*viewerPair{"v": {}}, sessions: map[string]string{"v": "connected"}}
	if _, e := d.clipboardAction(desktopRequest{Action: "clipboard-get", Handle: "v"}); e == nil {
		t.Fatal("disabled read permitted")
	}
	if _, e := d.clipboardAction(desktopRequest{Action: "clipboard-enable", Handle: "v", Enabled: true}); e != nil {
		t.Fatal(e)
	}
	if _, e := d.clipboardAction(desktopRequest{Action: "clipboard-set", Handle: "v", Text: "你好🙂"}); e != nil {
		t.Fatal(e)
	}
	if d.clipboardText != "你好🙂" {
		t.Fatal("text changed")
	}
	for _, text := range []string{"nul\x00", strings.Repeat("🙂", 16385), string([]byte{0xff})} {
		if _, e := d.clipboardAction(desktopRequest{Action: "clipboard-set", Handle: "v", Text: text}); e == nil {
			t.Fatal("invalid clipboard accepted")
		}
	}
	delete(d.sessions, "v")
	if _, e := d.clipboardAction(desktopRequest{Action: "clipboard-get", Handle: "v"}); e == nil {
		t.Fatal("closed session permitted")
	}
}

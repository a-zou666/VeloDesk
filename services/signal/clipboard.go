package main

import (
	"errors"
	"strings"
	"unicode/utf16"
	"unicode/utf8"
)

func validClipboard(text string) bool {
	return utf8.ValidString(text) && !strings.ContainsRune(text, 0) && len(utf16.Encode([]rune(text))) <= 32768
}

func (d *desktopBridge) clipboardAction(in desktopRequest) (any, error) {
	if d.viewers[in.Handle] == nil || d.sessions[in.Handle] == "" {
		return nil, errors.New("会话未连接")
	}
	if in.Action == "clipboard-enable" {
		d.viewers[in.Handle].clipboardEnabled = in.Enabled
		return map[string]bool{"ok": true}, nil
	}
	if !d.viewers[in.Handle].clipboardEnabled {
		return nil, errors.New("剪贴板共享未开启")
	}
	if in.Action == "clipboard-set" {
		if !validClipboard(in.Text) {
			return nil, errors.New("剪贴板文字过长或格式不正确")
		}
		if d.syntheticClipboard {
			d.clipboardText = in.Text
		} else if err := writeClipboard(in.Text); err != nil {
			return nil, err
		}
		return map[string]bool{"ok": true}, nil
	}
	if d.syntheticClipboard {
		return map[string]string{"text": d.clipboardText}, nil
	}
	value, err := readClipboard()
	return map[string]string{"text": value}, err
}

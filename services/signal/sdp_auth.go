package main

import (
	"crypto/hmac"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"errors"
	"strings"
)

func clientCapability(key string) string {
	sum := sha256.Sum256([]byte(key))
	return hex.EncodeToString(sum[:])
}
func validDescription(body string, sealed bool) bool {
	if !sealed {
		return strings.HasPrefix(body, "v=0")
	}
	header, sdp, ok := strings.Cut(body, "\n")
	return ok && strings.HasPrefix(header, "rp1:") && len(header) < 160 && strings.HasPrefix(sdp, "v=0")
}
func sealSDP(key, purpose, context, sdp string) string {
	mac := hmac.New(sha256.New, []byte(key))
	mac.Write([]byte(purpose + "\n" + context + "\n" + sdp))
	return "rp1:" + context + ":" + base64.RawURLEncoding.EncodeToString(mac.Sum(nil)) + "\n" + sdp
}
func openSDP(key, purpose, expected, body string) (string, string, error) {
	header, sdp, ok := strings.Cut(body, "\n")
	parts := strings.Split(header, ":")
	if !ok || len(parts) != 3 || parts[0] != "rp1" || len(parts[1]) != 43 || !strings.HasPrefix(sdp, "v=0") {
		return "", "", errors.New("invalid signed SDP")
	}
	if expected != "" && parts[1] != expected {
		return "", "", errors.New("SDP session mismatch")
	}
	actual, err := base64.RawURLEncoding.DecodeString(parts[2])
	if err != nil {
		return "", "", err
	}
	mac := hmac.New(sha256.New, []byte(key))
	mac.Write([]byte(purpose + "\n" + parts[1] + "\n" + sdp))
	if !hmac.Equal(actual, mac.Sum(nil)) {
		return "", "", errors.New("SDP authentication failed")
	}
	return sdp, parts[1], nil
}

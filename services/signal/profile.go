package main

import (
	"crypto/aes"
	"crypto/cipher"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"golang.org/x/crypto/pbkdf2"
	"os"
)

type savedDevice struct {
	ID    string `json:"id"`
	Name  string `json:"name"`
	Grant string `json:"grant"`
	Token string `json:"grantToken"`
	Key   string `json:"grantKey"`
}
type clientProfile struct {
	Username    string        `json:"username"`
	Token       string        `json:"token"`
	Vault       string        `json:"vault"`
	Device      string        `json:"device"`
	DeviceToken string        `json:"deviceToken"`
	Revision    int64         `json:"revision"`
	Name        string        `json:"name"`
	Unattended  bool          `json:"unattended,omitempty"`
	Saved       []savedDevice `json:"saved"`
}

func readProfile(path string) (clientProfile, error) {
	var p clientProfile
	b, e := os.ReadFile(path)
	if os.IsNotExist(e) {
		p.Name, _ = os.Hostname()
		return p, nil
	}
	if e != nil {
		return p, e
	}
	b, e = unprotectLocal(b)
	if e != nil {
		return p, e
	}
	e = json.Unmarshal(b, &p)
	return p, e
}
func saveProfile(path string, p clientProfile) error {
	b, e := json.Marshal(p)
	if e != nil {
		return e
	}
	b, e = protectLocal(b)
	if e != nil {
		return e
	}
	if e = os.WriteFile(path+".new", b, 0600); e != nil {
		return e
	}
	return replacePrivateFile(path+".new", path)
}
func accountKeys(password, salt string) (string, string, error) {
	b, e := hex.DecodeString(salt)
	if e != nil || len(b) != 32 {
		return "", "", errors.New("invalid salt")
	}
	k := pbkdf2.Key([]byte(password), b, 210000, 64, sha256.New)
	return hex.EncodeToString(k[:32]), base64.RawURLEncoding.EncodeToString(k[32:]), nil
}
func guestKey(code, salt string) (string, error) {
	b, e := hex.DecodeString(salt)
	if e != nil || len(b) != 32 {
		return "", errors.New("invalid salt")
	}
	return base64.RawURLEncoding.EncodeToString(pbkdf2.Key([]byte(code), b, 100000, 32, sha256.New)), nil
}
func sealBox(key, text string) (string, error) {
	k, e := base64.RawURLEncoding.DecodeString(key)
	if e != nil || len(k) != 32 {
		return "", errors.New("invalid vault key")
	}
	block, e := aes.NewCipher(k)
	if e != nil {
		return "", e
	}
	gcm, e := cipher.NewGCM(block)
	if e != nil {
		return "", e
	}
	nonce := make([]byte, gcm.NonceSize())
	if _, e = rand.Read(nonce); e != nil {
		return "", e
	}
	return base64.RawURLEncoding.EncodeToString(gcm.Seal(nonce, nonce, []byte(text), []byte("rdpplus-device-v1"))), nil
}
func openBox(key, box string) (string, error) {
	k, e := base64.RawURLEncoding.DecodeString(key)
	if e != nil || len(k) != 32 {
		return "", errors.New("invalid vault key")
	}
	b, e := base64.RawURLEncoding.DecodeString(box)
	if e != nil {
		return "", e
	}
	block, e := aes.NewCipher(k)
	if e != nil {
		return "", e
	}
	gcm, e := cipher.NewGCM(block)
	if e != nil || len(b) < 28 {
		return "", errors.New("invalid device box")
	}
	p, e := gcm.Open(nil, b[:12], b[12:], []byte("rdpplus-device-v1"))
	return string(p), e
}

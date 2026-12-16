package main

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/base64"
	"encoding/hex"
	"encoding/pem"
	"flag"
	"fmt"
	"io"
	"log"
	"math/big"
	"net/http"
	"sync"
	"time"
)

const maxSDP = 256 * 1024

type exchange struct {
	id, offer, answer string
	created           time.Time
}
type broker struct {
	mu        sync.Mutex
	token     string
	active    *exchange
	lastOffer time.Time
	sealed    bool
}

func secret() string {
	b := make([]byte, 32)
	if _, err := rand.Read(b); err != nil {
		panic(err)
	}
	return base64.RawURLEncoding.EncodeToString(b)
}
func authorized(r *http.Request, token string) bool {
	return subtle.ConstantTimeCompare([]byte(r.Header.Get("Authorization")), []byte("Bearer "+token)) == 1
}
func (b *broker) handler(host bool) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("Content-Type", "text/plain; charset=utf-8")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		if !authorized(r, b.token) {
			http.Error(w, "Unauthorized", 401)
			return
		}
		var body string
		if r.Method == "POST" || r.Method == "PUT" {
			data, err := io.ReadAll(http.MaxBytesReader(w, r.Body, maxSDP))
			if err != nil {
				http.Error(w, "Body too large", 413)
				return
			}
			body = string(data)
		}
		b.mu.Lock()
		defer b.mu.Unlock()
		if b.active != nil && time.Since(b.active.created) > 2*time.Hour {
			b.active = nil
		}
		switch {
		case r.URL.Path == "/v1/offer" && r.Method == "POST" && !host:
			// Authentication above and SDP validation below are unchanged. A valid
			// new offer atomically replaces the exchange; stale IDs cannot delete it.
			if time.Since(b.lastOffer) < time.Second {
				http.Error(w, "Try later", 429)
				return
			}
			if !validDescription(body, b.sealed) {
				http.Error(w, "Invalid SDP", 400)
				return
			}
			b.lastOffer = time.Now()
			b.active = &exchange{id: secret(), offer: body, created: time.Now()}
			w.WriteHeader(201)
			fmt.Fprint(w, b.active.id)
		case r.URL.Path == "/v1/pending" && r.Method == "GET" && host:
			if b.active == nil || b.active.answer != "" {
				w.WriteHeader(204)
				return
			}
			fmt.Fprintf(w, "%s\n%s", b.active.id, b.active.offer)
		case r.URL.Path == "/v1/answer" && r.Method == "PUT" && host:
			if b.active == nil || r.URL.Query().Get("id") != b.active.id {
				http.Error(w, "Stale session", 409)
				return
			}
			if !validDescription(body, b.sealed) {
				http.Error(w, "Invalid SDP", 400)
				return
			}
			b.active.answer = body
			w.WriteHeader(204)
		case r.URL.Path == "/v1/answer" && r.Method == "GET" && !host:
			if b.active == nil || r.URL.Query().Get("id") != b.active.id {
				http.Error(w, "Stale session", 409)
				return
			}
			if b.active.answer == "" {
				w.WriteHeader(204)
				return
			}
			fmt.Fprint(w, b.active.answer)
		case r.URL.Path == "/v1/session" && r.Method == "DELETE":
			if b.active == nil || r.URL.Query().Get("id") != b.active.id {
				http.Error(w, "Stale session", 409)
				return
			}
			b.active = nil
			w.WriteHeader(204)
		default:
			http.NotFound(w, r)
		}
	})
}
func certificate() (tls.Certificate, string, error) {
	return certificateFor(24 * time.Hour)
}
func certificateFor(lifetime time.Duration) (tls.Certificate, string, error) {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		return tls.Certificate{}, "", err
	}
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 128))
	if err != nil {
		return tls.Certificate{}, "", err
	}
	tpl := &x509.Certificate{SerialNumber: serial, Subject: pkix.Name{CommonName: "RDPPlus pairing"}, NotBefore: time.Now().Add(-time.Minute), NotAfter: time.Now().Add(lifetime), KeyUsage: x509.KeyUsageDigitalSignature, ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth}}
	der, err := x509.CreateCertificate(rand.Reader, tpl, tpl, &key.PublicKey, key)
	if err != nil {
		return tls.Certificate{}, "", err
	}
	pk, err := x509.MarshalPKCS8PrivateKey(key)
	if err != nil {
		return tls.Certificate{}, "", err
	}
	cert, err := tls.X509KeyPair(pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der}), pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: pk}))
	pin := sha256.Sum256(der)
	return cert, hex.EncodeToString(pin[:]), err
}
func (b *broker) hostHandler(hostToken string) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if !authorized(r, hostToken) {
			http.Error(w, "Unauthorized", 401)
			return
		}
		r.Header.Set("Authorization", "Bearer "+b.token)
		b.handler(true).ServeHTTP(w, r)
	})
}

// Injected by the Windows build; never hard-coded in the desktop page.
var version = "dev"

func main() {
	watchSignalParent()
	out := flag.String("session-dir", "session", "Private ephemeral session output directory")
	publicFile := flag.String("public-config", "", "Public server or Windows enrollment configuration")
	servePublic := flag.Bool("serve-public", false, "Run the public signaling and TURN server")
	stateDir := flag.String("state-dir", "", "Writable public account state directory")
	initPublic := flag.String("init-public", "", "Create a new private server configuration in this directory")
	publicIP := flag.String("public-ip", "", "Public IPv4 address for initialization")
	profile := flag.String("profile", "", "Private client profile for account discovery")
	desktop := flag.Bool("desktop", false, "Open the Windows desktop client")
	desktopCommand := flag.String("desktop-command", "", "Control an existing desktop client: shutdown")
	flag.Parse()
	if *desktopCommand != "" {
		if *desktopCommand == "installer-state" {
			if err := ensureDesktopStopped(*out); err != nil {
				log.Fatal(err)
			}
			return
		}
		if *desktopCommand != "shutdown" {
			log.Fatal("Unsupported desktop command")
		}
		if err := shutdownDesktop(*out); err != nil {
			log.Fatal(err)
		}
		return
	}
	if *desktop {
		if err := runDesktop(*publicFile, *out); err != nil {
			log.Fatal(err)
		}
		return
	}
	if *initPublic != "" {
		if err := initializePublic(*initPublic, *publicIP); err != nil {
			log.Fatal(err)
		}
		return
	}
	if *servePublic {
		log.Fatal(runPublic(*publicFile, *stateDir))
		return
	}
	if *publicFile != "" {
		log.Fatal(runPublicAgent(*publicFile, *out, *profile))
		return
	}
	log.Fatal("桌面共享需要通过 --public-config 配置服务器中继，旧的局域网直连模式已移除")
}

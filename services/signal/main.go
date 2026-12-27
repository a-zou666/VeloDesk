package main

import (
	"context"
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
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"math/big"
	"net/http"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"
)

const maxSDP = 256 * 1024

type exchange struct {
	id, offer, answer string
	created           time.Time
	protected         bool
}

// A reconnect ticket briefly protects the old exchange while the client is
// gathering ICE for its replacement.  The host's cleanup request for the old
// exchange must not win that race.  The reservation is cleared as soon as the
// replacement offer commits, on an explicit client disconnect, or when the
// replacement attempt fails.
type reconnectReservation struct {
	oldExchange string
	ticketHash  string
	expires     time.Time
}
type broker struct {
	mu        sync.Mutex
	token     string
	active    *exchange
	lastOffer time.Time
	sealed    bool
	notify    chan struct{}
	closed    bool
	room      string
	relay     *rdptRelay
	reconnect *reconnectReservation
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
func (b *broker) ensureNotifyLocked() chan struct{} {
	if b.notify == nil {
		b.notify = make(chan struct{})
	}
	return b.notify
}
func (b *broker) signalLocked() {
	old := b.ensureNotifyLocked()
	close(old)
	b.notify = make(chan struct{})
}
func brokerWaitSeconds(r *http.Request) time.Duration {
	value := strings.TrimSpace(r.Header.Get("Prefer"))
	if value == "" {
		return 0
	}
	for _, part := range strings.Split(value, ",") {
		part = strings.TrimSpace(part)
		if strings.HasPrefix(part, "wait=") {
			seconds, err := strconv.Atoi(strings.Trim(strings.TrimPrefix(part, "wait="), "\""))
			if err == nil && seconds > 0 {
				if seconds > 5 {
					seconds = 5
				}
				return time.Duration(seconds) * time.Second
			}
		}
	}
	return 0
}

// An answered protected exchange is bounded by its room lease and admission.
// Pending offers and legacy sessions retain the original age limit.
func (b *broker) expireLocked(now time.Time) {
	if x := b.active; x != nil && (!x.protected || x.answer == "") && now.Sub(x.created) >= 2*time.Hour {
		b.active = nil
		b.signalLocked()
	}
}

func (b *broker) hasExchange(id string, now time.Time) bool {
	b.mu.Lock()
	defer b.mu.Unlock()
	b.expireLocked(now)
	return !b.closed && b.active != nil && b.active.id == id
}

func (b *broker) expireReconnectLocked(now time.Time) {
	if b.reconnect != nil && !now.Before(b.reconnect.expires) {
		b.reconnect = nil
	}
}

func (b *broker) reserveReconnect(oldExchange, ticketHash string, expires time.Time) {
	b.mu.Lock()
	defer b.mu.Unlock()
	b.expireReconnectLocked(time.Now())
	if oldExchange == "" || ticketHash == "" || b.active == nil || b.active.id != oldExchange {
		return
	}
	b.reconnect = &reconnectReservation{oldExchange: oldExchange, ticketHash: ticketHash, expires: expires}
}

func (b *broker) replacementReservedLocked(exchange, ticketHash string, now time.Time) bool {
	b.expireReconnectLocked(now)
	return b.reconnect != nil && b.reconnect.oldExchange == exchange && b.reconnect.ticketHash == ticketHash
}

func (b *broker) clearReconnectLocked(exchange string) {
	if b.reconnect != nil && (exchange == "" || b.reconnect.oldExchange == exchange) {
		b.reconnect = nil
	}
}

func (b *broker) releaseReconnect(exchange string) {
	b.mu.Lock()
	b.clearReconnectLocked(exchange)
	b.mu.Unlock()
}

func (b *broker) attachRelayRoom(room string) {
	if room == "" {
		return
	}
	b.mu.Lock()
	if b.room == "" {
		b.room = room
		b.relay = defaultRdptRelay()
	}
	b.mu.Unlock()
}

func (b *broker) retireRelayLocked() {
	if b.relay != nil && b.room != "" {
		b.relay.revokeRoom(b.room)
	}
}

func (b *broker) waitForSignal(r *http.Request, host bool) bool {
	d := brokerWaitSeconds(r)
	if d <= 0 || (r.Method != "GET" || (r.URL.Path != "/v1/pending" && r.URL.Path != "/v1/answer")) {
		return true
	}
	deadline := time.NewTimer(d)
	defer deadline.Stop()
	for {
		b.mu.Lock()
		b.expireLocked(time.Now())
		// Only a live, matching, unanswered exchange can still produce
		// this answer. Deletion and takeover are final for the old ID.
		exclude := r.URL.Query().Get("exclude")
		wait := host && r.URL.Path == "/v1/pending" && (b.active == nil || b.active.answer != "" || b.active.id == exclude) ||
			!host && r.URL.Path == "/v1/answer" && b.active != nil && b.active.id == r.URL.Query().Get("id") && b.active.answer == ""
		if !wait || b.closed {
			b.mu.Unlock()
			return true
		}
		ch := b.ensureNotifyLocked()
		b.mu.Unlock()
		select {
		case <-r.Context().Done():
			return false
		case <-deadline.C:
			return true
		case <-ch:
		}
	}
}
func (b *broker) offer(body string, admission *admissionRecord) (int, string) {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.closed {
		return 404, "Host unavailable"
	}
	if time.Since(b.lastOffer) < time.Second {
		return 429, "Try later"
	}
	if !validDescription(body, b.sealed) {
		return 400, "Invalid SDP"
	}
	now := time.Now()
	b.expireLocked(now)
	next := &exchange{id: secret(), offer: body, created: now, protected: admission != nil}
	// The registry lock, when required, is already held. Never expose the
	// offer to a pending host before binding its admission to this exchange.
	if admission != nil {
		if b.room == "" {
			b.room, b.relay = admission.Room, defaultRdptRelay()
		}
		if admission.Parent != "" && (b.active == nil || b.active.id != admission.Parent) {
			return 403, "Stale session"
		}
		if admission.Parent != "" && !b.replacementReservedLocked(admission.Parent, admission.ReservationHash, now) {
			return 403, "Stale session"
		}
		if !admission.bind(next.id) {
			return 403, "Access ticket expired"
		}
		admission.broker = b
	}
	if b.active != nil {
		b.retireRelayLocked()
	}
	b.clearReconnectLocked("")
	b.lastOffer, b.active = now, next
	b.signalLocked()
	return http.StatusCreated, next.id
}

func writeOffer(w http.ResponseWriter, status int, result string) {
	if status != http.StatusCreated {
		http.Error(w, result, status)
		return
	}
	w.Header().Set("Content-Type", "text/plain; charset=utf-8")
	w.Header().Set("X-VeloDesk-Exchange", result)
	w.WriteHeader(status)
	fmt.Fprint(w, result)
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
		if room := r.URL.Query().Get("room"); room != "" {
			b.attachRelayRoom(room)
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
		if !host && r.URL.Path == "/v1/offer" && r.Method == http.MethodPost {
			status, result := b.offer(body, nil)
			writeOffer(w, status, result)
			return
		}
		if !b.waitForSignal(r, host) {
			return
		}
		status, result := b.reply(r, host, body)
		if status >= 400 {
			http.Error(w, result, status)
			return
		}
		w.WriteHeader(status)
		if result != "" {
			io.WriteString(w, result)
		}
	})
}

// Snapshot the response before writing to a potentially slow peer. Neither a
// long poll nor a blocked network write can keep a takeover from proceeding.
func (b *broker) reply(r *http.Request, host bool, body string) (int, string) {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.closed {
		return http.StatusNotFound, "Host unavailable"
	}
	b.expireLocked(time.Now())
	b.expireReconnectLocked(time.Now())
	if r.URL.Path == "/v1/pending" && r.Method == http.MethodGet && host {
		if b.active == nil || b.active.answer != "" || b.active.id == r.URL.Query().Get("exclude") {
			return http.StatusNoContent, ""
		}
		return http.StatusOK, b.active.id + "\n" + b.active.offer
	}
	answer := r.URL.Path == "/v1/answer" && ((host && r.Method == http.MethodPut) || (!host && r.Method == http.MethodGet))
	end := r.URL.Path == "/v1/session" && r.Method == http.MethodDelete
	if !answer && !end {
		return http.StatusNotFound, "404 page not found"
	}
	requested := r.URL.Query().Get("id")
	if end && host && b.reconnect != nil && b.reconnect.oldExchange == requested && b.active != nil && b.active.id == requested {
		return http.StatusConflict, "Replacement in progress"
	}
	if b.active == nil || requested != b.active.id {
		return http.StatusConflict, "Stale session"
	}
	if end {
		b.active = nil
		b.clearReconnectLocked(requested)
		b.retireRelayLocked()
		b.signalLocked()
		return http.StatusNoContent, ""
	}
	if host {
		if b.active.answer != "" {
			if b.active.answer != body {
				return http.StatusConflict, "Answer already set"
			}
			return http.StatusNoContent, ""
		}
		if !validDescription(body, b.sealed) {
			return http.StatusBadRequest, "Invalid SDP"
		}
		b.active.answer = body
		b.signalLocked()
		return http.StatusNoContent, ""
	}
	if b.active.answer == "" {
		return http.StatusNoContent, ""
	}
	return http.StatusOK, b.active.answer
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
	unattended := flag.Bool("unattended-agent", false, "Run the installed headless unattended host agent")
	desktopCommand := flag.String("desktop-command", "", "Control an existing desktop client: shutdown")
	trayOnly := flag.Bool("tray-only", false, "Start the desktop bridge without opening a workbench window")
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
	if *unattended {
		if *desktop || *trayOnly || *publicFile != "" || *out != "session" {
			log.Fatal("unattended mode uses only the installed service configuration")
		}
		err := runUnattendedAgent()
		if errors.Is(err, errHostRevoked) {
			os.Exit(42)
		}
		if err != nil && !errors.Is(err, context.Canceled) {
			log.Fatal(err)
		}
		return
	}
	if *desktop || *trayOnly {
		if err := runDesktop(*publicFile, *out, *trayOnly); err != nil {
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

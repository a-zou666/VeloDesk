package main

import (
	"crypto/hmac"
	"crypto/sha1"
	"crypto/tls"
	"crypto/x509"
	"encoding/base64"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"net/netip"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/pion/turn/v4"
)

type publicConfig struct {
	PublicIP        string `json:"publicIP"`
	PublicIPv6      string `json:"publicIPv6,omitempty"`
	SignalPort      int    `json:"signalPort"`
	TurnPort        int    `json:"turnPort"`
	RelayMin        uint16 `json:"relayMin"`
	RelayMax        uint16 `json:"relayMax"`
	EnrollmentToken string `json:"enrollmentToken"`
	TurnSecret      string `json:"turnSecret"`
	Certificate     string `json:"certificate"`
	PrivateKey      string `json:"privateKey"`
}
type enrollmentConfig struct {
	Server          string `json:"server"`
	Pin             string `json:"pin"`
	EnrollmentToken string `json:"enrollmentToken"`
	RelayOnly       bool   `json:"relayOnly"`
}
type iceConfig struct {
	URLs      []string `json:"urls"`
	Username  string   `json:"username"`
	Password  string   `json:"password"`
	RelayOnly bool     `json:"relayOnly"`
	// RDPT relay entries ("ip:port"), on the TURN port (rdpt_relay.go). Older clients ignore it.
	RdptRelay []string `json:"rdptRelay,omitempty"`
}

func writeNewJSON(path string, value any) error {
	bytes, err := json.MarshalIndent(value, "", "  ")
	if err != nil {
		return err
	}
	file, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
	if err != nil {
		return err
	}
	defer file.Close()
	_, err = file.Write(append(bytes, '\n'))
	return err
}
func initializePublic(directory, ip string) error {
	if addr := net.ParseIP(ip); addr == nil || addr.To4() == nil {
		return errors.New("public IPv4 address required")
	}
	if err := os.MkdirAll(directory, 0700); err != nil {
		return err
	}
	cert, pin, err := certificateFor(365 * 24 * time.Hour)
	if err != nil {
		return err
	}
	key, err := x509.MarshalPKCS8PrivateKey(cert.PrivateKey)
	if err != nil {
		return err
	}
	config := publicConfig{PublicIP: ip, SignalPort: 25565, TurnPort: 3478, RelayMin: 50000, RelayMax: 50063,
		EnrollmentToken: secret(), TurnSecret: secret(),
		Certificate: string(pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: cert.Certificate[0]})),
		PrivateKey:  string(pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: key}))}
	if err = writeNewJSON(filepath.Join(directory, "server.json"), config); err != nil {
		return err
	}
	enrollment := enrollmentConfig{Server: fmt.Sprintf("https://%s:%d", ip, config.SignalPort), Pin: pin, EnrollmentToken: config.EnrollmentToken}
	if err = writeNewJSON(filepath.Join(directory, "public-server.json"), enrollment); err != nil {
		return err
	}
	fmt.Println("Created private server.json and public-server.json; keep enrollment configuration on your Windows host.")
	return nil
}

type publicRoom struct {
	broker    *broker
	hostToken string
	expires   time.Time
}
type publicHub struct {
	mu              sync.Mutex
	config          publicConfig
	stateDir        string
	rooms           map[string]*publicRoom
	registry        *registry
	turnMu          sync.Mutex
	turnAllocations map[turnAllocationKey]struct{}
}

func (h *publicHub) lookup(id string) *publicRoom {
	h.mu.Lock()
	defer h.mu.Unlock()
	room := h.rooms[id]
	if room != nil && time.Now().After(room.expires) {
		delete(h.rooms, id)
		return nil
	}
	return room
}
func validRoomID(id string) bool {
	if len(id) != 43 {
		return false
	}
	for i := 0; i < len(id); i++ {
		c := id[i]
		ok := (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'
		if !ok {
			return false
		}
	}
	return true
}

func (h *publicHub) handler() http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		if strings.HasPrefix(r.URL.Path, "/v2/") && h.registry != nil {
			h.registry.handler(h).ServeHTTP(w, r)
			return
		}
		if r.URL.Path == "/healthz" && r.Method == "GET" {
			fmt.Fprint(w, "rdpplus-public-v1")
			return
		}
		if r.URL.Path == "/v1/diag-log" {
			token := strings.TrimPrefix(r.Header.Get("Authorization"), "Bearer ")
			if r.Method == http.MethodPost {
				authorizedRequest := authorized(r, h.config.EnrollmentToken) || h.registry != nil && h.registry.validLogin(token) || h.validDiagRoomToken(token) || h.validDiagRoomToken(r.URL.Query().Get("token"))
				if !authorizedRequest {
					http.Error(w, "Unauthorized", http.StatusUnauthorized)
					return
				}
				if h.stateDir == "" {
					http.Error(w, "Diagnostic log storage unavailable", http.StatusServiceUnavailable)
					return
				}
				data, err := io.ReadAll(http.MaxBytesReader(w, r.Body, 64<<10))
				if err != nil {
					var maxBytesErr *http.MaxBytesError
					if errors.As(err, &maxBytesErr) {
						http.Error(w, "Diagnostic log too large", http.StatusRequestEntityTooLarge)
					} else {
						http.Error(w, "Invalid diagnostic log", http.StatusBadRequest)
					}
					return
				}
				var input struct {
					Source string   `json:"source"`
					Device string   `json:"device"`
					Lines  []string `json:"lines"`
				}
				if err := json.Unmarshal(data, &input); err != nil {
					http.Error(w, "Invalid diagnostic log", http.StatusBadRequest)
					return
				}
				if len(input.Lines) > viewerLogLines {
					input.Lines = input.Lines[len(input.Lines)-viewerLogLines:]
				}
				if err := appendDiagLog(h.stateDir, input.Source, input.Device, input.Lines, time.Now()); err != nil {
					http.Error(w, "Diagnostic log write failed", http.StatusInternalServerError)
					return
				}
				for _, line := range input.Lines {
					clean := scrubViewerLine(line)
					if strings.Contains(clean, "RDPT_STOP") || strings.Contains(clean, "RDPT_SUSPECT") || strings.Contains(clean, "RDPT_PATH_CHANGE") || strings.Contains(clean, "ANOMALY_") {
						log.Printf("DIAG_EVENT source=%s line=%s", safeDiagLabel(input.Source, 32), clean)
					}
				}
				w.WriteHeader(http.StatusNoContent)
				return
			}
			if r.Method == http.MethodGet {
				if !authorized(r, h.config.EnrollmentToken) && !(h.registry != nil && h.registry.validLogin(token)) {
					http.Error(w, "Unauthorized", http.StatusUnauthorized)
					return
				}
				if h.stateDir == "" {
					http.Error(w, "Diagnostic log storage unavailable", http.StatusServiceUnavailable)
					return
				}
				count := 200
				if raw := r.URL.Query().Get("lines"); raw != "" {
					if parsed, err := strconv.Atoi(raw); err == nil {
						count = parsed
					}
				}
				if count < 1 {
					count = 1
				}
				if count > 1000 {
					count = 1000
				}
				body, err := readDiagLogTail(h.stateDir, count, time.Now())
				if err != nil {
					http.Error(w, "Diagnostic log read failed", http.StatusInternalServerError)
					return
				}
				w.Header().Set("Content-Type", "text/plain; charset=utf-8")
				_, _ = io.WriteString(w, body)
				return
			}
			http.Error(w, "Method not allowed", http.StatusMethodNotAllowed)
			return
		}
		if r.URL.Path == "/v1/register" && r.Method == "POST" {
			if !authorized(r, h.config.EnrollmentToken) && !(h.registry != nil && h.registry.validLogin(strings.TrimPrefix(r.Header.Get("Authorization"), "Bearer "))) {
				http.Error(w, "Unauthorized", 401)
				return
			}
			var input struct {
				ClientToken string `json:"clientToken"`
				Room        string `json:"room"`
			}
			if err := json.NewDecoder(http.MaxBytesReader(w, r.Body, 1024)).Decode(&input); err != nil || len(input.ClientToken) != 64 {
				http.Error(w, "Invalid registration", 400)
				return
			}
			h.mu.Lock()
			defer h.mu.Unlock()
			for id, room := range h.rooms {
				if time.Now().After(room.expires) {
					delete(h.rooms, id)
				}
			}
			if len(h.rooms) >= 16 {
				http.Error(w, "Too many host sessions; retry after 90 seconds", 429)
				return
			}
			id, token := secret(), secret()
			if validRoomID(input.Room) && h.rooms[input.Room] == nil {
				id = input.Room
			}
			h.rooms[id] = &publicRoom{broker: &broker{token: input.ClientToken, sealed: true}, hostToken: token, expires: time.Now().Add(90 * time.Second)}
			w.Header().Set("Content-Type", "application/json")
			w.WriteHeader(201)
			json.NewEncoder(w).Encode(map[string]string{"room": id, "hostToken": token})
			return
		}
		id := r.URL.Query().Get("room")
		room := h.lookup(id)
		if room == nil {
			http.Error(w, "Host unavailable", 404)
			return
		}
		host := strings.HasPrefix(r.URL.Path, "/h/")
		if host {
			if !authorized(r, room.hostToken) {
				http.Error(w, "Unauthorized", 401)
				return
			}
		} else if !authorized(r, room.broker.token) {
			http.Error(w, "Unauthorized", 401)
			return
		}
		if host {
			h.mu.Lock()
			room.expires = time.Now().Add(90 * time.Second)
			h.mu.Unlock()
			r.URL.Path = strings.TrimPrefix(r.URL.Path, "/h")
		}
		if r.URL.Path == "/v1/lease" && r.Method == "PUT" && host {
			w.WriteHeader(204)
			return
		}
		if r.URL.Path == "/v1/unregister" && r.Method == "DELETE" && host {
			h.mu.Lock()
			delete(h.rooms, id)
			h.mu.Unlock()
			w.WriteHeader(204)
			return
		}
		if r.URL.Path == "/v1/ice" && r.Method == "GET" {
			role := "client"
			if host {
				role = "host"
			}
			username := fmt.Sprintf("%d:%s:%s", time.Now().Add(3*time.Hour).Unix(), id, role)
			address := fmt.Sprintf("%s:%d", h.config.PublicIP, h.config.TurnPort)
			w.Header().Set("Content-Type", "application/json")
			json.NewEncoder(w).Encode(iceConfig{URLs: []string{"turn:" + address + "?transport=udp", "turn:" + address + "?transport=tcp"}, Username: username, Password: h.turnPassword(username), RdptRelay: rdptRelayAddresses(h.config)})
			return
		}
		if host {
			room.broker.hostHandler(room.hostToken).ServeHTTP(w, r)
		} else {
			room.broker.handler(false).ServeHTTP(w, r)
		}
	})
}

func (h *publicHub) validDiagRoomToken(token string) bool {
	if token == "" {
		return false
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	now := time.Now()
	for id, room := range h.rooms {
		if now.After(room.expires) {
			delete(h.rooms, id)
			continue
		}
		if equalSecret(token, room.hostToken) || room.broker != nil && equalSecret(token, room.broker.token) {
			return true
		}
	}
	return false
}
func (h *publicHub) turnPassword(username string) string {
	mac := hmac.New(sha1.New, []byte(h.config.TurnSecret))
	mac.Write([]byte(username))
	return base64.StdEncoding.EncodeToString(mac.Sum(nil))
}
func (h *publicHub) turnAuth(username, realm string, src net.Addr) ([]byte, bool) {
	return h.turnAuthAt(username, realm, src, time.Now())
}
func (h *publicHub) turnCredentialExpiry(username, realm string, now time.Time) (int64, bool) {
	fields := strings.Split(username, ":")
	if len(fields) != 3 || realm != "rdpplus" {
		return 0, false
	}
	expires, err := strconv.ParseInt(fields[0], 10, 64)
	if err != nil || expires <= 0 || expires > now.Add(3*time.Hour+time.Minute).Unix() || h.lookup(fields[1]) == nil {
		return 0, false
	}
	if fields[2] != "host" && fields[2] != "client" {
		return 0, false
	}
	return expires, true
}
func (h *publicHub) turnAuthAt(username, realm string, src net.Addr, now time.Time) ([]byte, bool) {
	expires, ok := h.turnCredentialExpiry(username, realm, now)
	if !ok {
		return nil, false
	}
	if expires <= now.Unix() {
		// Pion authenticates Refresh, CreatePermission and ChannelBind again.
		// Only successful allocation creation (after MESSAGE-INTEGRITY checks)
		// grants this exception; an auth attempt cannot seed it. Room expiry or
		// revocation above still rejects renewal. Pion rechecks integrity below.
		h.turnMu.Lock()
		_, active := h.turnAllocations[turnSource(src, username)]
		h.turnMu.Unlock()
		if src == nil || !active {
			return nil, false
		}
	}
	return turn.GenerateAuthKey(username, realm, h.turnPassword(username)), true
}
func publicPeer(_ net.Addr, ip net.IP) bool {
	addr, err := netip.ParseAddr(ip.String())
	if err != nil {
		return false
	}
	addr = addr.Unmap()
	if !addr.Is4() || !addr.IsGlobalUnicast() || addr.IsPrivate() || addr.IsLoopback() || addr.IsLinkLocalUnicast() {
		return false
	}
	for _, block := range []string{"0.0.0.0/8", "100.64.0.0/10", "192.0.0.0/24", "198.18.0.0/15", "240.0.0.0/4"} {
		if netip.MustParsePrefix(block).Contains(addr) {
			return false
		}
	}
	return true
}
func runPublic(file, stateDirectory string) error {
	data, err := os.ReadFile(file)
	if err != nil {
		return err
	}
	var c publicConfig
	if err = json.Unmarshal(data, &c); err != nil {
		return err
	}
	if net.ParseIP(c.PublicIP).To4() == nil || c.SignalPort < 1024 || c.SignalPort > 65535 || c.TurnPort < 1024 || c.TurnPort > 65535 || c.RelayMin < 1024 || c.RelayMax <= c.RelayMin || c.RelayMax-c.RelayMin > 255 || len(c.EnrollmentToken) != 43 || len(c.TurnSecret) != 43 {
		return errors.New("invalid public server configuration")
	}
	cert, err := tls.X509KeyPair([]byte(c.Certificate), []byte(c.PrivateKey))
	if err != nil {
		return err
	}
	h := &publicHub{config: c, stateDir: stateDirectory, rooms: make(map[string]*publicRoom)}
	storePath := registryPath(file)
	if stateDirectory != "" {
		if err = os.MkdirAll(stateDirectory, 0700); err != nil {
			return err
		}
		storePath = filepath.Join(stateDirectory, "accounts.json")
	}
	h.registry, err = loadRegistry(storePath)
	if err != nil {
		return err
	}
	https, err := net.Listen("tcp4", fmt.Sprintf(":%d", c.SignalPort))
	if err != nil {
		return err
	}
	defer https.Close()
	udp, err := net.ListenPacket("udp4", fmt.Sprintf(":%d", c.TurnPort))
	if err != nil {
		return err
	}
	if conn, ok := udp.(*net.UDPConn); ok {
		if err := conn.SetReadBuffer(16 << 20); err != nil {
			log.Printf("warning: set TURN UDP read buffer: %v", err)
		}
		if err := conn.SetWriteBuffer(16 << 20); err != nil {
			log.Printf("warning: set TURN UDP write buffer: %v", err)
		}
	}
	defer udp.Close()
	tcp, err := net.Listen("tcp4", fmt.Sprintf(":%d", c.TurnPort))
	if err != nil {
		return err
	}
	defer tcp.Close()
	// RDPT relay datagrams share the TURN port (no new firewall rule); see rdpt_relay.go.
	rdpt := newRdptRelay(h.relayCredentials, time.Now)
	if c.PublicIPv6 != "" {
		if a, e := netip.ParseAddr(c.PublicIPv6); e != nil || !a.Is6() || a.Is4In6() {
			return errors.New("invalid publicIPv6")
		}
		udp6, e := net.ListenPacket("udp6", fmt.Sprintf("[::]:%d", c.TurnPort))
		if e != nil {
			return e
		}
		if conn, ok := udp6.(*net.UDPConn); ok {
			if err := conn.SetReadBuffer(16 << 20); err != nil {
				log.Printf("warning: set TURN UDP6 read buffer: %v", err)
			}
			if err := conn.SetWriteBuffer(16 << 20); err != nil {
				log.Printf("warning: set TURN UDP6 write buffer: %v", err)
			}
		}
		defer udp6.Close()
		go serveRelayOnly(udp6, rdpt)
	}
	generator := &turn.RelayAddressGeneratorPortRange{RelayAddress: net.ParseIP(c.PublicIP), Address: "0.0.0.0", MinPort: c.RelayMin, MaxPort: c.RelayMax, MaxRetries: 64}
	relayConfig := h.turnServerConfig(time.Now)
	relayConfig.PacketConnConfigs = []turn.PacketConnConfig{{PacketConn: &relayDemux{PacketConn: udp, relay: rdpt}, RelayAddressGenerator: generator, PermissionHandler: publicPeer}}
	relayConfig.ListenerConfigs = []turn.ListenerConfig{{Listener: tcp, RelayAddressGenerator: generator, PermissionHandler: publicPeer}}
	relay, err := turn.NewServer(relayConfig)
	if err != nil {
		return err
	}
	defer relay.Close()
	server := &http.Server{Handler: h.handler(), ReadHeaderTimeout: 5 * time.Second, ReadTimeout: 12 * time.Second, WriteTimeout: 15 * time.Second, IdleTimeout: 30 * time.Second, MaxHeaderBytes: 8192}
	fmt.Printf("RDPPlus HTTPS :%d, authenticated TURN UDP/TCP :%d (+RDPT relay), relay UDP %d-%d\n", c.SignalPort, c.TurnPort, c.RelayMin, c.RelayMax)
	return server.Serve(tls.NewListener(https, &tls.Config{Certificates: []tls.Certificate{cert}, MinVersion: tls.VersionTLS12}))
}

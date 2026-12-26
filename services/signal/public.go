package main

import (
	"context"
	"crypto/hmac"
	"crypto/sha1"
	"crypto/tls"
	"crypto/x509"
	"encoding/base64"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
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
	RelayEndpoint   string `json:"relayEndpoint,omitempty"`
}
type enrollmentConfig struct {
	Server          string `json:"server"`
	Pin             string `json:"pin"`
	EnrollmentToken string `json:"enrollmentToken"`
}
type iceConfig struct {
	URLs     []string `json:"urls"`
	Username string   `json:"username"`
	Password string   `json:"password"`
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
	config := publicConfig{PublicIP: ip, SignalPort: 25565, TurnPort: 3478, RelayMin: 50000, RelayMax: 50255,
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
	broker      *broker
	hostToken   string
	expires     time.Time
	authVersion int
	device      string
	revision    int64
}
type publicHub struct {
	mu                  sync.Mutex
	config              publicConfig
	stateDir            string
	rooms               map[string]*publicRoom
	registry            *registry
	relay               *rdptRelay
	diagCursors         map[string]diagCursor
	diagCursorDirty     bool
	diagCursorLastFlush time.Time
	turnMu              sync.Mutex
	turnAllocations     map[turnAllocationKey]*turnRelaySocket
	turnPending         map[turnAllocationKey]*publicRoom
	turnSockets         sync.Map // relay address object -> *turnRelaySocket until Pion announces creation
}

// Use a single lock order for registration, revocation and admission:
// registry -> hub -> broker. Never wait for a request body under these locks.
func (h *publicHub) lookup(id string) *publicRoom {
	h.mu.Lock()
	defer h.mu.Unlock()
	room := h.rooms[id]
	if room != nil && !time.Now().Before(room.expires) {
		h.revokeRoomLocked(id)
		return nil
	}
	return room
}

func (h *publicHub) revokeRoom(id string) {
	h.mu.Lock()
	defer h.mu.Unlock()
	h.revokeRoomLocked(id)
}

func (h *publicHub) revokeRoomLocked(id string) {
	h.closeRoomLocked(id, false)
}

// Check idleness and stop accepting offers under the same broker lock.
func (h *publicHub) closeRoomLocked(id string, idleOnly bool) bool {
	room := h.rooms[id]
	if room != nil && room.broker != nil {
		b := room.broker
		b.mu.Lock()
		if idleOnly {
			b.expireLocked(time.Now())
			if b.active != nil {
				b.mu.Unlock()
				return false
			}
		}
		b.active, b.closed = nil, true
		b.signalLocked()
		b.mu.Unlock()
	}
	delete(h.rooms, id)
	if room != nil {
		h.releaseTurnRoom(room)
	}
	if h.relay != nil {
		h.relay.revokeRoom(id)
	}
	return true
}

func (h *publicHub) expireRoomsLocked(now time.Time) {
	for id, room := range h.rooms {
		if !now.Before(room.expires) {
			h.revokeRoomLocked(id)
		}
	}
}

func (h *publicHub) maintainRooms(ctx context.Context) {
	ticker := time.NewTicker(time.Second)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case now := <-ticker.C:
			h.mu.Lock()
			h.expireRoomsLocked(now)
			h.mu.Unlock()
			if r := h.registry; r != nil {
				r.mu.Lock()
				r.sweepAdmissionsLocked(h, now)
				r.sweepGrantBoxesLocked(now.Unix())
				r.mu.Unlock()
			}
		}
	}
}

func relayRoomLimit() int { return configuredRelayRoomLimit() }

func authV2Rollout() (strict bool, err error) {
	switch strings.ToLower(strings.TrimSpace(os.Getenv("RDPPLUS_AUTH_V2_ROLLOUT"))) {
	case "", "compat":
		return false, nil
	case "strict":
		return true, nil
	default:
		return true, errors.New("RDPPLUS_AUTH_V2_ROLLOUT must be compat or strict")
	}
}

func (h *publicHub) iceConfigFor(room, role string, upgraded bool) iceConfig {
	if role != "host" {
		role = "client"
	}
	username := fmt.Sprintf("%d:%s:%s", time.Now().Add(3*time.Hour).Unix(), room, role)
	address := h.config.RelayEndpoint
	if address == "" {
		address = net.JoinHostPort(h.config.PublicIP, strconv.Itoa(h.config.TurnPort))
	}
	// Clients always receive one fixed UDP destination. Legacy host parsers
	// also use the RDPT list as an allowlist for older viewers' first rcand.
	relays := []string{address}
	if !upgraded && role == "host" && h.config.RelayEndpoint == "" && h.config.PublicIPv6 != "" {
		relays = rdptRelayAddresses(h.config)
	}
	return iceConfig{URLs: []string{"turn:" + address + "?transport=udp"}, Username: username, Password: h.turnPassword(username), RdptRelay: relays}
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

func (h *publicHub) register(w http.ResponseWriter, r *http.Request, strict bool) {
	var input struct {
		ClientToken string `json:"clientToken"`
		Room        string `json:"room"`
		Device      string `json:"device"`
		Revision    int64  `json:"revision"`
		AuthVersion int    `json:"authVersion"`
	}
	if err := json.NewDecoder(http.MaxBytesReader(w, r.Body, 1024)).Decode(&input); err != nil {
		http.Error(w, "Invalid registration", 400)
		return
	}
	token, bearer := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
	if !bearer || token == "" {
		http.Error(w, "Unauthorized", 401)
		return
	}
	switch input.AuthVersion {
	case 2:
		if h.registry == nil || !h.registry.verifyHostCredential(input.Device, token, input.Revision) {
			http.Error(w, "Unauthorized", 401)
			return
		}
	case 0, 1:
		if strict || input.Device != "" || input.Revision != 0 ||
			(!authorized(r, h.config.EnrollmentToken) && (h.registry == nil || !h.registry.validLogin(token))) {
			http.Error(w, "Unauthorized", 401)
			return
		}
		input.AuthVersion = 1
	default:
		http.Error(w, "Unsupported auth version", 400)
		return
	}
	if len(input.ClientToken) != 64 {
		http.Error(w, "Invalid registration", 400)
		return
	}
	// Recheck after bcrypt, keeping the device stable until the room exists.
	if input.AuthVersion == 2 {
		h.registry.mu.Lock()
		if !h.registry.hostRegistrationCurrentLocked(input.Device, input.Revision) {
			h.registry.mu.Unlock()
			http.Error(w, "Enrollment is no longer valid", 401)
			return
		}
	}
	h.mu.Lock()
	now := time.Now()
	h.expireRoomsLocked(now)
	var result registration
	if len(h.rooms) < relayRoomLimit() {
		id := secret()
		// A protected room always gets a new ID. Previous admissions and
		// relay credentials cannot carry over to another registration.
		if input.AuthVersion == 1 && validRoomID(input.Room) && h.rooms[input.Room] == nil {
			id = input.Room
		}
		result = registration{Room: id, HostToken: secret(), AuthVersion: input.AuthVersion, Revision: input.Revision}
		h.rooms[id] = &publicRoom{broker: &broker{token: input.ClientToken, sealed: true}, hostToken: result.HostToken,
			expires: now.Add(90 * time.Second), authVersion: input.AuthVersion, device: input.Device, revision: input.Revision}
	}
	h.mu.Unlock()
	if input.AuthVersion == 2 {
		h.registry.mu.Unlock()
	}
	if result.Room == "" {
		http.Error(w, "Too many host sessions; retry after 90 seconds", 429)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(http.StatusCreated)
	json.NewEncoder(w).Encode(result)
}

func (h *publicHub) handler() http.Handler {
	strict, rolloutErr := authV2Rollout()
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		if rolloutErr != nil {
			http.Error(w, rolloutErr.Error(), http.StatusServiceUnavailable)
			return
		}
		if strings.HasPrefix(r.URL.Path, "/v2/") && h.registry != nil {
			h.registry.handler(h).ServeHTTP(w, r)
			return
		}
		if r.URL.Path == "/healthz" && r.Method == "GET" {
			fmt.Fprint(w, "rdpplus-public-v1")
			return
		}
		if r.URL.Path == "/v1/diag-log" {
			h.diagLog(w, r)
			return
		}
		if r.URL.Path == "/v1/register" && r.Method == "POST" {
			h.register(w, r, strict)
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
		ticket := r.Header.Get("X-VeloDesk-Access")
		protected := room.authVersion >= 2
		if host {
			r.URL.Path = strings.TrimPrefix(r.URL.Path, "/h")
			h.mu.Lock()
			if h.rooms[id] != room {
				h.mu.Unlock()
				http.Error(w, "Host unavailable", 404)
				return
			}
			if r.URL.Path == "/v1/unregister" && r.Method == http.MethodDelete {
				h.revokeRoomLocked(id)
				h.mu.Unlock()
				w.WriteHeader(204)
				return
			}
			if r.URL.Path == "/v1/lease" && r.Method == http.MethodPut &&
				r.URL.Query().Get("rotate") == "idle" && h.closeRoomLocked(id, true) {
				h.mu.Unlock()
				w.WriteHeader(http.StatusGone)
				return
			}
			room.expires = time.Now().Add(90 * time.Second)
			h.mu.Unlock()
			if r.URL.Path == "/v1/lease" && r.Method == http.MethodPut {
				w.WriteHeader(204)
				return
			}
		} else if (strict && !protected) || (protected && (h.registry == nil || !h.registry.allowClient(room, id, ticket, r))) {
			http.Error(w, "Access ticket required", http.StatusForbidden)
			return
		}
		if r.URL.Path == "/v1/ice" && r.Method == "GET" {
			role := "client"
			if host {
				role = "host"
			}
			w.Header().Set("Content-Type", "application/json")
			json.NewEncoder(w).Encode(h.iceConfigFor(id, role, room.authVersion >= 2))
			return
		}
		if host {
			room.broker.hostHandler(room.hostToken).ServeHTTP(w, r)
		} else {
			if protected && r.Method == http.MethodPost && r.URL.Path == "/v1/resume" {
				h.registry.resumeHolder(w, room, id, ticket, r.URL.Query().Get("id"))
				return
			}
			if protected && r.Method == http.MethodPost && r.URL.Path == "/v1/offer" {
				h.registry.admitOffer(w, r, room, id, ticket)
				return
			}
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
			h.revokeRoomLocked(id)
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
	expires, room := h.turnCredential(username, realm, now)
	return expires, room != nil
}
func (h *publicHub) turnCredential(username, realm string, now time.Time) (int64, *publicRoom) {
	fields := strings.Split(username, ":")
	if len(fields) != 3 || realm != "rdpplus" {
		return 0, nil
	}
	expires, err := strconv.ParseInt(fields[0], 10, 64)
	if err != nil || expires <= 0 || expires > now.Add(3*time.Hour+time.Minute).Unix() {
		return 0, nil
	}
	if fields[2] != "host" && fields[2] != "client" {
		return 0, nil
	}
	return expires, h.lookup(fields[1])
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
func (c publicConfig) validate() error {
	ip, err := netip.ParseAddr(c.PublicIP)
	if err != nil || !ip.Is4() || c.SignalPort < 1024 || c.SignalPort > 65535 || c.TurnPort < 1024 || c.TurnPort > 65535 || c.RelayMin < 1024 || c.RelayMax <= c.RelayMin || len(c.EnrollmentToken) != 43 || len(c.TurnSecret) != 43 {
		return errors.New("invalid public server configuration")
	}
	if n := int(c.RelayMax) - int(c.RelayMin) + 1; n < maxTurnAllocations() {
		return fmt.Errorf("relayMin..relayMax has %d UDP ports for %d TURN allocations; expand the pool and firewall (default 50000-50255)", n, maxTurnAllocations())
	}
	if c.TurnPort >= int(c.RelayMin) && c.TurnPort <= int(c.RelayMax) {
		return errors.New("TURN listener must be outside relayMin..relayMax")
	}
	if c.RelayEndpoint != "" {
		endpoint, parseErr := netip.ParseAddrPort(c.RelayEndpoint)
		if parseErr != nil || endpoint.String() != c.RelayEndpoint || endpoint.Port() == 0 {
			return errors.New("invalid relayEndpoint")
		}
		if !endpoint.Addr().Is4() {
			return errors.New("relayEndpoint requires IPv4: the IPv6 listener only supports RDPT, not TURN")
		}
	}
	return nil
}

func runPublic(file, stateDirectory string) error {
	if _, err := authV2Rollout(); err != nil {
		return err
	}
	data, err := os.ReadFile(file)
	if err != nil {
		return err
	}
	var c publicConfig
	if err = json.Unmarshal(data, &c); err != nil {
		return err
	}
	if err = c.validate(); err != nil {
		return err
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
	udp, err := net.ListenUDP("udp4", &net.UDPAddr{Port: c.TurnPort})
	if err != nil {
		return err
	}
	defer udp.Close()
	if err = configureRelayUDP(udp); err != nil {
		return fmt.Errorf("configure relay UDP4: %w", err)
	}
	tcp, err := net.Listen("tcp4", fmt.Sprintf(":%d", c.TurnPort))
	if err != nil {
		return err
	}
	defer tcp.Close()
	// RDPT relay datagrams share the TURN port (no new firewall rule); see rdpt_relay.go.
	rdpt := newRdptRelay(h.relayCredentials, time.Now)
	h.relay = rdpt
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go rdpt.runMaintenance(ctx)
	go h.maintainRooms(ctx)
	if c.PublicIPv6 != "" {
		if a, e := netip.ParseAddr(c.PublicIPv6); e != nil || !a.Is6() || a.Is4In6() {
			return errors.New("invalid publicIPv6")
		}
		udp6, e := net.ListenUDP("udp6", &net.UDPAddr{IP: net.IPv6unspecified, Port: c.TurnPort})
		if e != nil {
			return e
		}
		defer udp6.Close()
		if err = configureRelayUDP(udp6); err != nil {
			return fmt.Errorf("configure relay UDP6: %w", err)
		}
		go serveRelayOnly(udp6, rdpt)
	}
	generator := h.trackTurnSockets(&turn.RelayAddressGeneratorPortRange{RelayAddress: net.ParseIP(c.PublicIP), Address: "0.0.0.0", MinPort: c.RelayMin, MaxPort: c.RelayMax, MaxRetries: 64})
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

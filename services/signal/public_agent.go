package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"crypto/tls"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/netip"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"
)

type pinnedRemote struct {
	config   enrollmentConfig
	client   *http.Client
	lifetime context.Context // optional lifetime of a supervised agent
}

func newPinnedRemote(config enrollmentConfig) (*pinnedRemote, error) {
	endpoint, err := url.Parse(config.Server)
	if err != nil || endpoint.Scheme != "https" || endpoint.Hostname() == "" || endpoint.User != nil || endpoint.RawQuery != "" || endpoint.Fragment != "" || (endpoint.Path != "" && endpoint.Path != "/") {
		return nil, errors.New("invalid public server HTTPS address")
	}
	expected, err := hex.DecodeString(config.Pin)
	if err != nil || len(expected) != 32 || (len(config.EnrollmentToken) != 0 && len(config.EnrollmentToken) != 43) {
		return nil, errors.New("invalid public server fingerprint or enrollment token")
	}
	config.Server = strings.TrimRight(config.Server, "/")
	transport := &http.Transport{TLSClientConfig: &tls.Config{MinVersion: tls.VersionTLS12, InsecureSkipVerify: true,
		VerifyConnection: func(state tls.ConnectionState) error {
			if len(state.PeerCertificates) == 0 {
				return errors.New("missing server certificate")
			}
			cert := state.PeerCertificates[0]
			now := time.Now()
			if now.Before(cert.NotBefore) || now.After(cert.NotAfter) {
				return errors.New("public server certificate expired")
			}
			hash := sha256.Sum256(cert.Raw)
			if !bytes.Equal(hash[:], expected) {
				return errors.New("public server certificate fingerprint mismatch")
			}
			return nil
		}}, MaxIdleConnsPerHost: 4, IdleConnTimeout: 30 * time.Second}
	return &pinnedRemote{config: config, client: &http.Client{Transport: transport, Timeout: 10 * time.Second, CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}}, nil
}
func (p *pinnedRemote) request(method, path, token, body string) (int, string, error) {
	return p.requestEncodingWithHeaders(method, path, token, body, "", nil)
}
func (p *pinnedRemote) requestWithAccess(method, path, token, body, access, prefer string) (int, string, error) {
	headers := http.Header{}
	if method == http.MethodGet && strings.HasPrefix(path, "/v1/answer?") && prefer == "wait=5" {
		headers.Set("Prefer", "wait=5")
	}
	if access != "" {
		headers.Set("X-VeloDesk-Access", access)
	}
	return p.requestEncodingWithHeaders(method, path, token, body, "", headers)
}
func (p *pinnedRemote) requestEncoding(method, path, token, body, encoding string) (int, string, error) {
	return p.requestEncodingWithHeaders(method, path, token, body, encoding, nil)
}
func (p *pinnedRemote) requestEncodingWithHeaders(method, path, token, body, encoding string, headers http.Header) (int, string, error) {
	req, err := http.NewRequest(method, p.config.Server+path, strings.NewReader(body))
	if err != nil {
		return 0, "", err
	}
	if p.lifetime != nil {
		req = req.WithContext(p.lifetime)
	}
	req.Header.Set("Authorization", "Bearer "+token)
	for key, values := range headers {
		for _, value := range values {
			req.Header.Add(key, value)
		}
	}
	if strings.SplitN(path, "?", 2)[0] == "/v1/diag-log" {
		req.Header.Set("Content-Type", "application/json")
		if encoding != "" {
			req.Header.Set("Content-Encoding", encoding)
		}
	} else {
		req.Header.Set("Content-Type", "application/sdp")
	}
	response, err := p.client.Do(req)
	if err != nil {
		return 0, "", err
	}
	defer response.Body.Close()
	data, err := io.ReadAll(io.LimitReader(response.Body, maxSDP+1))
	if err != nil {
		return 0, "", err
	}
	if len(data) > maxSDP {
		return 0, "", errors.New("public response too large")
	}
	return response.StatusCode, string(data), nil
}

type registration struct {
	Room        string `json:"room"`
	HostToken   string `json:"hostToken"`
	AuthVersion int    `json:"authVersion,omitempty"`
	Revision    int64  `json:"revision,omitempty"`
}

// rp1 offers have no authenticated timestamp. Never forget a nonce while
// its pairing key is usable. Rotate at an idle lease, with headroom for
// in-session quality changes and a forced renewal on sustained takeovers.
const (
	rotateAfterOffers = 240
	maxPairingOffers  = 512
)

type publicAgent struct {
	remote              *pinnedRemote
	registration        registration
	pairKey, localToken string
	mu                  sync.Mutex
	offers              map[string]string
	rotateNow           bool
	// Re-registration after the server forgot the room (restart, or the PC slept past the
	// 90 s lease); nil in tests that build the agent by hand.
	enrollToken    string
	device         string
	hostCredential string
	revision       int64
	authVersion    int
	directory      string
	linkQuery      url.Values
	roomLost       func()
}

// Errors that mean the credential itself is no longer accepted; everything else is retried.
type agentFatal struct{ error }

func (a *publicAgent) current() registration {
	a.mu.Lock()
	defer a.mu.Unlock()
	return a.registration
}
func (a *publicAgent) remotePathFor(room, path string) string {
	separator := "?"
	if strings.Contains(path, "?") {
		separator = "&"
	}
	return "/h" + path + separator + "room=" + url.QueryEscape(room)
}
func (a *publicAgent) remotePath(path string) string {
	return a.remotePathFor(a.current().Room, path)
}

// link is the pairing link for the current room (rooms change after re-registration).
func (a *publicAgent) link() (string, string) {
	a.mu.Lock()
	defer a.mu.Unlock()
	r := a.registration
	q := url.Values{}
	for k, v := range a.linkQuery {
		q[k] = v
	}
	q.Set("key", a.pairKey)
	q.Set("room", r.Room)
	q.Set("relay", "1")
	return "rdpplus://pair?" + q.Encode(), r.Room
}

// The lease loop serializes registrations. Publish the room, pairing key and
// replay cache together only after registration succeeds.
func (a *publicAgent) register() error {
	a.mu.Lock()
	prev, key := a.registration.Room, a.pairKey
	rotate := prev != "" && (a.authVersion == 2 || len(a.offers) >= rotateAfterOffers)
	a.mu.Unlock()
	if rotate {
		key = secret()
	}
	payload := map[string]any{"clientToken": clientCapability(key)}
	if a.authVersion == 2 {
		payload["device"], payload["revision"], payload["authVersion"] = a.device, a.revision, 2
	}
	if !rotate && a.authVersion != 2 && validRoomID(prev) {
		payload["room"] = prev
	}
	body, err := json.Marshal(payload)
	if err != nil {
		return err
	}
	auth := a.enrollToken
	if a.authVersion == 2 {
		auth = a.hostCredential
	}
	code, response, err := a.remote.request("POST", "/v1/register", auth, string(body))
	if err != nil {
		return err
	}
	if code == 401 || code == 403 {
		return agentFatal{fmt.Errorf("public server registration rejected (%d)", code)}
	}
	if code != 201 {
		return fmt.Errorf("public server registration rejected (%d)", code)
	}
	var registered registration
	if err = json.Unmarshal([]byte(response), &registered); err != nil || !validRoomID(registered.Room) || !validRoomID(registered.HostToken) ||
		(a.authVersion == 2 && (registered.AuthVersion != 2 || registered.Revision != a.revision)) {
		return errors.New("invalid public registration")
	}
	a.mu.Lock()
	a.registration, a.pairKey, a.rotateNow = registered, key, false
	if rotate || a.offers == nil {
		a.offers = make(map[string]string)
	}
	a.mu.Unlock()
	if a.directory != "" && a.authVersion != 2 {
		link, _ := a.link()
		if err = os.WriteFile(filepath.Join(a.directory, "pairing.txt"), []byte(link+"\n"), 0600); err != nil {
			return err
		}
	}
	return nil
}

// renew keeps the room alive. A room the server no longer knows is replaced; network
// errors are left for the next attempt so a short outage never ends sharing.
func (a *publicAgent) renew() error {
	a.mu.Lock()
	r, count, force := a.registration, len(a.offers), a.rotateNow
	a.mu.Unlock()
	method, path := "PUT", "/v1/lease"
	if force {
		method, path = "DELETE", "/v1/unregister"
	} else if count >= rotateAfterOffers {
		path += "?rotate=idle"
	}
	code, _, err := a.remote.request(method, a.remotePathFor(r.Room, path), r.HostToken, "")
	if err != nil {
		return nil
	}
	if code == 404 || code == 401 || code == 410 || (force && code == 204) {
		fmt.Printf("PUBLIC_ROOM_RENEW status=%d; registering again\n", code)
		if err = a.register(); err != nil {
			fmt.Println("PUBLIC_REGISTER failed:", err)
			var fatal agentFatal
			if errors.As(err, &fatal) {
				return err
			}
			return nil
		}
		fmt.Println("PUBLIC_REGISTER ok")
	}
	return nil
}

func (ice iceConfig) validRelay(protected bool) bool {
	if len(ice.URLs) < 1 || len(ice.URLs) > 2 || len(ice.RdptRelay) < 1 || len(ice.RdptRelay) > 2 ||
		(protected && (len(ice.URLs) != 1 || len(ice.RdptRelay) != 1)) ||
		ice.Username == "" || ice.Password == "" || strings.ContainsAny(ice.Username+ice.Password, "\r\n") {
		return false
	}
	addr, err := netip.ParseAddrPort(ice.RdptRelay[0])
	return err == nil && addr.Port() != 0 && ice.URLs[0] == "turn:"+addr.String()+"?transport=udp"
}

func (a *publicAgent) handler() http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if !authorized(r, a.localToken) {
			http.Error(w, "Unauthorized", 401)
			return
		}
		valid := (r.Method == "GET" && (r.URL.Path == "/v1/pending" || r.URL.Path == "/v1/ice")) ||
			(r.Method == "PUT" && r.URL.Path == "/v1/answer") || (r.Method == "DELETE" && r.URL.Path == "/v1/session")
		if !valid {
			http.NotFound(w, r)
			return
		}
		body, err := io.ReadAll(http.MaxBytesReader(w, r.Body, maxSDP-256))
		if err != nil {
			http.Error(w, "Body too large", 413)
			return
		}
		a.mu.Lock()
		reg, key := a.registration, a.pairKey
		a.mu.Unlock()
		text := string(body)
		if r.Method == "PUT" && r.URL.Path == "/v1/answer" {
			if !strings.HasPrefix(text, "v=0") || len(r.URL.Query().Get("id")) != 43 {
				http.Error(w, "Invalid answer", 400)
				return
			}
			text = sealSDP(key, "answer", r.URL.Query().Get("id"), text)
		}
		headers := http.Header{}
		if r.URL.Path == "/v1/pending" && r.Header.Get("Prefer") == "wait=5" {
			headers.Set("Prefer", "wait=5")
		}
		code, response, err := a.remote.requestEncodingWithHeaders(r.Method, a.remotePathFor(reg.Room, r.URL.RequestURI()), reg.HostToken, text, "", headers)
		if a.current() != reg {
			http.Error(w, "Room replaced", http.StatusConflict)
			return
		}
		if err != nil {
			http.Error(w, "Public signal unreachable", 502)
			return
		}
		if code == 404 && a.roomLost != nil {
			a.roomLost()
		}
		if code == 200 && r.URL.Path == "/v1/pending" {
			id, signed, ok := strings.Cut(response, "\n")
			if !ok || len(id) != 43 {
				http.Error(w, "Invalid public offer", 502)
				return
			}
			sdp, nonce, err := openSDP(key, "offer", "", signed)
			if err != nil {
				http.Error(w, "Offer authentication failed", 403)
				return
			}
			a.mu.Lock()
			if a.registration != reg {
				a.mu.Unlock()
				http.Error(w, "Room replaced", 409)
				return
			}
			previous, seen := a.offers[nonce]
			if !seen {
				if len(a.offers) >= maxPairingOffers {
					a.rotateNow = true
					a.mu.Unlock()
					if a.roomLost != nil {
						a.roomLost()
					}
					http.Error(w, "Pairing renewal in progress", 409)
					return
				}
				a.offers[nonce] = id
			}
			a.mu.Unlock()
			if seen && previous != id {
				http.Error(w, "Replayed offer", 403)
				return
			}
			response = id + "\n" + sdp
		}
		if code == 200 && r.URL.Path == "/v1/ice" {
			var ice iceConfig
			if err = json.Unmarshal([]byte(response), &ice); err != nil || !ice.validRelay(reg.AuthVersion >= 2) {
				http.Error(w, "Invalid relay configuration", 502)
				return
			}
			relayLines := make([]string, 0, len(ice.RdptRelay))
			for _, entry := range ice.RdptRelay {
				address, parseErr := netip.ParseAddrPort(entry)
				if parseErr != nil || address.Port() == 0 {
					http.Error(w, "Invalid RDPT relay configuration", 502)
					return
				}
				relayLines = append(relayLines, "rdpt-relay "+address.String())
			}
			// W3 reads two URL lines, then deduplicates equal URLs. Both
			// slots name the same UDP endpoint, with no fallback carrier.
			response = "rdpplus-ice-v1\n" + ice.URLs[0] + "\n" + ice.URLs[0] + "\n" + ice.Username + "\n" + ice.Password + "\nrelay\n"
			if len(relayLines) > 0 {
				response += strings.Join(relayLines, "\n") + "\n"
			}
		}
		w.Header().Set("Cache-Control", "no-store")
		w.WriteHeader(code)
		io.WriteString(w, response)
	})
}
func runPublicAgent(configFile, directory, profilePath string) error {
	data, err := os.ReadFile(configFile)
	if err != nil {
		return err
	}
	var config enrollmentConfig
	if err = json.Unmarshal(data, &config); err != nil {
		return err
	}
	remote, err := newPinnedRemote(config)
	if err != nil {
		return err
	}
	defer remote.client.CloseIdleConnections()
	var profile clientProfile
	if profilePath != "" {
		profile, err = readProfile(profilePath)
		if err != nil {
			return err
		}
		if profile.Token != "" {
			config.EnrollmentToken = profile.Token
		}
	}
	agent := &publicAgent{remote: remote, pairKey: secret(), localToken: secret(), offers: make(map[string]string), enrollToken: config.EnrollmentToken}
	if err = agent.register(); err != nil {
		return err
	}
	defer func() {
		r := agent.current()
		remote.request("DELETE", agent.remotePathFor(r.Room, "/v1/unregister"), r.HostToken, "")
	}()
	local, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		return err
	}
	defer local.Close()
	if err = os.MkdirAll(directory, 0700); err != nil {
		return err
	}
	endpoint, _ := url.Parse(remote.config.Server)
	port := endpoint.Port()
	if port == "" {
		port = "443"
	}
	agent.linkQuery = url.Values{"host": {endpoint.Hostname()}, "port": {port}, "pin": {config.Pin}}
	agent.directory = directory
	if err = agent.publishHostConfig(directory, local); err != nil {
		return err
	}
	link, _ := agent.link()
	if err = os.WriteFile(filepath.Join(directory, "pairing.txt"), []byte(link+"\n"), 0600); err != nil {
		return err
	}
	fmt.Println("Public pairing ready; link saved in the private session directory.")
	server := &http.Server{Handler: agent.handler(), ReadHeaderTimeout: 5 * time.Second, ReadTimeout: 12 * time.Second, WriteTimeout: 15 * time.Second, IdleTimeout: 30 * time.Second, MaxHeaderBytes: 8192}
	// Lease renewal also notices a room the server forgot and replaces it.
	renewNow := make(chan struct{}, 1)
	roomLost := func() {
		select {
		case renewNow <- struct{}{}:
		default:
		}
	}
	agent.roomLost = roomLost
	telemetryContext, stopTelemetry := context.WithCancel(context.Background())
	telemetryDone := make(chan struct{})
	identityDirectory := filepath.Dir(profilePath)
	if profilePath == "" {
		identityDirectory = filepath.Dir(directory)
	}
	go func() {
		defer close(telemetryDone)
		if err := agent.runHostDiagnostics(telemetryContext, directory, identityDirectory); err != nil {
			fmt.Println("HOST_DIAG stopped:", err)
		}
	}()
	defer func() { stopTelemetry(); <-telemetryDone }()
	if profilePath != "" {
		ctx, cancel := context.WithCancel(context.Background())
		defer cancel()
		discovery := &discoveryAgent{remote: remote, profile: profile, profilePath: profilePath, current: agent.link, directory: directory, roomLost: roomLost}
		go func() {
			if err := discovery.run(ctx); err != nil {
				fmt.Println("Device sharing stopped:", err)
				server.Close()
			}
		}()
	}
	done := make(chan struct{})
	defer close(done)
	go func() {
		timer := time.NewTicker(20 * time.Second)
		defer timer.Stop()
		for {
			select {
			case <-done:
				return
			case <-timer.C:
			case <-renewNow:
			}
			if err := agent.renew(); err != nil {
				fmt.Println("Public sharing stopped:", err)
				server.Close()
				return
			}
		}
	}()
	return server.Serve(local)
}

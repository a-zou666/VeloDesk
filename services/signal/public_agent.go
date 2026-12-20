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
	config enrollmentConfig
	client *http.Client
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
	return p.requestEncoding(method, path, token, body, "")
}
func (p *pinnedRemote) requestEncoding(method, path, token, body, encoding string) (int, string, error) {
	req, err := http.NewRequest(method, p.config.Server+path, strings.NewReader(body))
	if err != nil {
		return 0, "", err
	}
	req.Header.Set("Authorization", "Bearer "+token)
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
	Room      string `json:"room"`
	HostToken string `json:"hostToken"`
}
type publicAgent struct {
	remote              *pinnedRemote
	registration        registration
	pairKey, localToken string
	mu                  sync.Mutex
	offers              map[string]string
	// Re-registration after the server forgot the room (restart, or the PC slept past the
	// 90 s lease); nil in tests that build the agent by hand.
	enrollToken string
	directory   string
	linkQuery   url.Values
	roomLost    func()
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
	r := a.current()
	q := url.Values{}
	for k, v := range a.linkQuery {
		q[k] = v
	}
	q.Set("room", r.Room)
	q.Set("relay", "1")
	return "rdpplus://pair?" + q.Encode(), r.Room
}

// register obtains a room for the same pairing key, reusing the prior room ID if available.
func (a *publicAgent) register() error {
	payload := map[string]string{"clientToken": clientCapability(a.pairKey)}
	if prev := a.current().Room; len(prev) == 43 {
		payload["room"] = prev
	}
	body, _ := json.Marshal(payload)
	code, response, err := a.remote.request("POST", "/v1/register", a.enrollToken, string(body))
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
	if err = json.Unmarshal([]byte(response), &registered); err != nil || len(registered.Room) != 43 || len(registered.HostToken) != 43 {
		return errors.New("invalid public registration")
	}
	a.mu.Lock()
	a.registration = registered
	a.offers = make(map[string]string)
	a.mu.Unlock()
	if a.directory != "" {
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
	r := a.current()
	code, _, err := a.remote.request("PUT", a.remotePathFor(r.Room, "/v1/lease"), r.HostToken, "")
	if err != nil || code == 204 {
		return nil
	}
	if code == 404 || code == 401 {
		fmt.Printf("PUBLIC_ROOM_LOST status=%d; registering again\n", code)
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
		text := string(body)
		if r.Method == "PUT" && r.URL.Path == "/v1/answer" {
			if !strings.HasPrefix(text, "v=0") || len(r.URL.Query().Get("id")) != 43 {
				http.Error(w, "Invalid answer", 400)
				return
			}
			text = sealSDP(a.pairKey, "answer", r.URL.Query().Get("id"), text)
		}
		reg := a.current()
		code, response, err := a.remote.request(r.Method, a.remotePathFor(reg.Room, r.URL.RequestURI()), reg.HostToken, text)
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
			sdp, nonce, err := openSDP(a.pairKey, "offer", "", signed)
			if err != nil {
				http.Error(w, "Offer authentication failed", 403)
				return
			}
			a.mu.Lock()
			previous, seen := a.offers[nonce]
			if !seen {
				if len(a.offers) >= 256 {
					a.mu.Unlock()
					http.Error(w, "Restart host to renew pairing", 409)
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
			if err = json.Unmarshal([]byte(response), &ice); err != nil || len(ice.URLs) != 2 || len(ice.RdptRelay) > 2 {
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
			response = "rdpplus-ice-v1\n" + strings.Join(ice.URLs, "\n") + "\n" + ice.Username + "\n" + ice.Password + "\nrelay\n"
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
	agent.linkQuery = url.Values{"host": {endpoint.Hostname()}, "port": {port}, "pin": {config.Pin}, "key": {agent.pairKey}}
	agent.directory = directory
	if err = os.WriteFile(filepath.Join(directory, "host.conf"), []byte("http://"+local.Addr().String()+"\n"+agent.localToken+"\npublic\n"), 0600); err != nil {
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

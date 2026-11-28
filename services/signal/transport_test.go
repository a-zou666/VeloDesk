package main

import (
	"crypto/sha256"
	"crypto/tls"
	"encoding/hex"
	"fmt"
	"net/http"
	"net/http/httptest"
	"reflect"
	"testing"
	"time"
)

func TestStunUsesSameUdpEndpointWithoutCredentialsOrTcpAddresses(t *testing.T) {
	got := stunURLs([]string{"turn:192.0.2.1:3478?transport=udp", "turn:192.0.2.1:3478?transport=tcp", "turn:[2001:db8::1]:3478?transport=udp", "turn:192.0.2.1:3478", "turn:user@host:3478", "turns:example.test:5349"})
	want := []string{"stun:192.0.2.1:3478", "stun:[2001:db8::1]:3478"}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("unexpected STUN URLs: %v", got)
	}
}

func TestHostCapabilityIsSeparate(t *testing.T) {
	b := &broker{token: "client-secret"}
	for _, c := range []struct {
		host  bool
		token string
		want  int
	}{
		{true, "client-secret", 401}, {true, "host-secret", 204},
		{false, "host-secret", 401}, {false, "client-secret", 404},
	} {
		h := b.handler(false)
		if c.host {
			h = b.hostHandler("host-secret")
		}
		req := httptest.NewRequest("GET", "/v1/pending", nil)
		req.Header.Set("Authorization", "Bearer "+c.token)
		out := httptest.NewRecorder()
		h.ServeHTTP(out, req)
		if out.Code != c.want {
			t.Fatalf("host=%v status=%d want=%d", c.host, out.Code, c.want)
		}
	}
}

func TestPinnedHTTPS(t *testing.T) {
	cert, pin, err := certificate()
	if err != nil {
		t.Fatal(err)
	}
	server := httptest.NewUnstartedServer((&broker{token: "client-secret"}).handler(false))
	server.TLS = &tls.Config{Certificates: []tls.Certificate{cert}, MinVersion: tls.VersionTLS12}
	server.StartTLS()
	defer server.Close()
	transport := &http.Transport{TLSClientConfig: &tls.Config{
		// Pairing authenticates the exact out-of-band certificate fingerprint.
		InsecureSkipVerify: true, MinVersion: tls.VersionTLS12,
		VerifyConnection: func(state tls.ConnectionState) error {
			hash := sha256.Sum256(state.PeerCertificates[0].Raw)
			if hex.EncodeToString(hash[:]) != pin {
				return fmt.Errorf("pin mismatch")
			}
			return nil
		},
	}}
	defer transport.CloseIdleConnections()
	client := &http.Client{Transport: transport, Timeout: 5 * time.Second}
	response, err := client.Get(server.URL + "/v1/answer")
	if err != nil {
		t.Fatal(err)
	}
	response.Body.Close()
	if response.StatusCode != 401 {
		t.Fatal("unauthorized request was accepted")
	}
	transport.CloseIdleConnections()
	pin = "incorrect"
	badTransport := transport.Clone()
	defer badTransport.CloseIdleConnections()
	client.Transport = badTransport
	if response, err = client.Get(server.URL); err == nil {
		response.Body.Close()
		t.Fatal("wrong certificate fingerprint was accepted")
	}
}

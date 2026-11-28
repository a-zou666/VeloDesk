package main

import (
	"encoding/binary"
	"encoding/json"
	"fmt"
	"io"
	"net"
	"net/url"
	"os"
	"strconv"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"github.com/pion/stun/v3"
	"github.com/pion/turn/v4"
)

type turnTestSocket struct {
	t                  *testing.T
	conn               net.Conn
	username, password string
	nonce              stun.Nonce
}

type turnTestPeer stun.XORMappedAddress

func (p turnTestPeer) AddTo(m *stun.Message) error {
	return stun.XORMappedAddress(p).AddToAs(m, stun.AttrXORPeerAddress)
}

func (s *turnTestSocket) request(method stun.Method, authenticated bool, attrs ...stun.Setter) *stun.Message {
	s.t.Helper()
	setters := []stun.Setter{stun.TransactionID, stun.NewType(method, stun.ClassRequest)}
	setters = append(setters, attrs...)
	if authenticated {
		setters = append(setters, stun.NewUsername(s.username), stun.NewRealm("rdpplus"), s.nonce,
			stun.NewLongTermIntegrity(s.username, "rdpplus", s.password))
	}
	msg := stun.MustBuild(setters...)
	if err := s.conn.SetDeadline(time.Now().Add(3 * time.Second)); err != nil {
		s.t.Fatal(err)
	}
	if _, err := s.conn.Write(msg.Raw); err != nil {
		s.t.Fatal(err)
	}
	data := make([]byte, 2048)
	var n int
	var err error
	if s.conn.RemoteAddr().Network() == "tcp" {
		_, err = io.ReadFull(s.conn, data[:20])
		if err == nil {
			n = 20 + int(binary.BigEndian.Uint16(data[2:4]))
			if n > len(data) {
				s.t.Fatal("oversized TURN response")
			}
			_, err = io.ReadFull(s.conn, data[20:n])
		}
	} else {
		n, err = s.conn.Read(data)
	}
	if err != nil {
		s.t.Fatal(err)
	}
	out := &stun.Message{Raw: data[:n]}
	if err := out.Decode(); err != nil {
		s.t.Fatal(err)
	}
	if out.TransactionID != msg.TransactionID {
		s.t.Fatal("TURN transaction mismatch")
	}
	return out
}

func turnLifetime(seconds uint32) stun.RawAttribute {
	value := make([]byte, 4)
	binary.BigEndian.PutUint32(value, seconds)
	return stun.RawAttribute{Type: stun.AttrLifetime, Value: value}
}

func requireTurnClass(t *testing.T, response *stun.Message, want stun.MessageClass) {
	t.Helper()
	if response.Type.Class != want {
		var code stun.ErrorCodeAttribute
		_ = code.GetFrom(response)
		t.Fatalf("TURN %s: class=%s error=%d, want %s", response.Type.Method, response.Type.Class, code.Code, want)
	}
}

// Uses the real Pion server over UDP and TCP, with only the credential clock
// advanced. No three-hour sleep, fake peer notifications, or public credentials.
func TestTURNExistingAllocationSurvivesCredentialExpiry(t *testing.T) {
	for _, network := range []string{"udp", "tcp"} {
		t.Run(network, func(t *testing.T) {
			start := time.Now()
			var offset atomic.Int64
			now := func() time.Time { return start.Add(time.Duration(offset.Load())) }
			h := &publicHub{config: publicConfig{TurnSecret: secret()}, rooms: map[string]*publicRoom{
				"test-room": {expires: start.Add(time.Hour)},
			}}
			udp, err := net.ListenPacket("udp4", "127.0.0.1:0")
			if err != nil {
				t.Fatal(err)
			}
			defer udp.Close()
			tcp, err := net.Listen("tcp4", "127.0.0.1:0")
			if err != nil {
				t.Fatal(err)
			}
			defer tcp.Close()
			generator := &turn.RelayAddressGeneratorStatic{RelayAddress: net.IPv4(127, 0, 0, 1), Address: "127.0.0.1"}
			config := h.turnServerConfig(now)
			config.PacketConnConfigs = []turn.PacketConnConfig{{PacketConn: udp, RelayAddressGenerator: generator}}
			config.ListenerConfigs = []turn.ListenerConfig{{Listener: tcp, RelayAddressGenerator: generator}}
			server, err := turn.NewServer(config)
			if err != nil {
				t.Fatal(err)
			}
			defer server.Close()
			username := fmt.Sprintf("%d:test-room:client", start.Add(3*time.Hour).Unix())
			open := func() *turnTestSocket {
				t.Helper()
				addr := udp.LocalAddr().String()
				if network == "tcp" {
					addr = tcp.Addr().String()
				}
				conn, err := net.Dial(network+"4", addr)
				if err != nil {
					t.Fatal(err)
				}
				t.Cleanup(func() { conn.Close() })
				socket := &turnTestSocket{t: t, conn: conn, username: username, password: h.turnPassword(username)}
				challenge := socket.request(stun.MethodAllocate, false)
				requireTurnClass(t, challenge, stun.ClassErrorResponse)
				if err := socket.nonce.GetFrom(challenge); err != nil {
					t.Fatal(err)
				}
				return socket
			}
			transport := stun.RawAttribute{Type: stun.AttrRequestedTransport, Value: []byte{17, 0, 0, 0}}
			socket := open()
			// A failed MESSAGE-INTEGRITY check cannot create a renewal exception.
			bad := open()
			bad.password = "wrong-password"
			requireTurnClass(t, bad.request(stun.MethodAllocate, true, transport), stun.ClassErrorResponse)
			allocated := socket.request(stun.MethodAllocate, true, transport, turnLifetime(600))
			requireTurnClass(t, allocated, stun.ClassSuccessResponse)
			var relay stun.XORMappedAddress
			if err := relay.GetFromAs(allocated, stun.AttrXORRelayedAddress); err != nil {
				t.Fatal(err)
			}
			for _, age := range []time.Duration{3*time.Hour - time.Second, 3*time.Hour + time.Second, 24 * time.Hour, 7 * 24 * time.Hour} {
				offset.Store(int64(age))
				requireTurnClass(t, socket.request(stun.MethodRefresh, true, turnLifetime(600)), stun.ClassSuccessResponse)
				t.Logf("authenticated Refresh accepted at credential clock +%s", age)
			}
			bad.password = h.turnPassword(username)
			requireTurnClass(t, bad.request(stun.MethodAllocate, true, transport), stun.ClassErrorResponse)
			// Permission and channel renewals authenticate independently of Refresh.
			peer, err := net.ListenPacket("udp4", "127.0.0.1:0")
			if err != nil {
				t.Fatal(err)
			}
			defer peer.Close()
			peerAddr := peer.LocalAddr().(*net.UDPAddr)
			xorPeer := turnTestPeer{IP: peerAddr.IP, Port: peerAddr.Port}
			requireTurnClass(t, socket.request(stun.MethodCreatePermission, true, xorPeer), stun.ClassSuccessResponse)
			requireTurnClass(t, socket.request(stun.MethodChannelBind, true, xorPeer,
				stun.RawAttribute{Type: stun.AttrChannelNumber, Value: []byte{0x40, 0, 0, 0}}), stun.ClassSuccessResponse)
			payload := []byte("synthetic-turn-renewal")
			indication := stun.MustBuild(stun.TransactionID, stun.NewType(stun.MethodSend, stun.ClassIndication), xorPeer,
				stun.RawAttribute{Type: stun.AttrData, Value: payload})
			if _, err := socket.conn.Write(indication.Raw); err != nil {
				t.Fatal(err)
			}
			peer.SetReadDeadline(time.Now().Add(3 * time.Second))
			buf := make([]byte, 100)
			n, from, err := peer.ReadFrom(buf)
			if err != nil || string(buf[:n]) != string(payload) || from.String() != (&net.UDPAddr{IP: relay.IP, Port: relay.Port}).String() {
				t.Fatalf("relay payload after expiry: n=%d error=%v", n, err)
			}
			// An authenticated request alone must never grant renewal eligibility.
			fresh := open()
			requireTurnClass(t, fresh.request(stun.MethodAllocate, true, transport), stun.ClassErrorResponse)
			socket.password = "wrong-password"
			requireTurnClass(t, socket.request(stun.MethodRefresh, true, turnLifetime(600)), stun.ClassErrorResponse)
			socket.password = h.turnPassword(username)
			// Expired room and explicit revocation both override a live allocation.
			h.mu.Lock()
			h.rooms["test-room"].expires = time.Now().Add(-time.Second)
			h.mu.Unlock()
			requireTurnClass(t, socket.request(stun.MethodRefresh, true, turnLifetime(600)), stun.ClassErrorResponse)
			h.mu.Lock()
			delete(h.rooms, "test-room")
			h.mu.Unlock()
			requireTurnClass(t, socket.request(stun.MethodRefresh, true, turnLifetime(600)), stun.ClassErrorResponse)
			h.mu.Lock()
			h.rooms["test-room"] = &publicRoom{expires: time.Now().Add(time.Hour)}
			h.mu.Unlock()
			requireTurnClass(t, socket.request(stun.MethodRefresh, true, turnLifetime(0)), stun.ClassSuccessResponse)
			// Deallocation removes the exception, even for the original socket.
			requireTurnClass(t, socket.request(stun.MethodAllocate, true, transport), stun.ClassErrorResponse)
			h.turnMu.Lock()
			remaining := len(h.turnAllocations)
			h.turnMu.Unlock()
			if remaining != 0 {
				t.Fatalf("retained %d deleted allocations", remaining)
			}
		})
	}
}

func TestTURNRenewalIsBoundToCredentialAndTransport(t *testing.T) {
	now := time.Now()
	h := &publicHub{config: publicConfig{TurnSecret: secret()}, rooms: map[string]*publicRoom{
		"room": {expires: now.Add(time.Hour)}, "other": {expires: now.Add(time.Hour)},
	}}
	username := fmt.Sprintf("%d:room:host", now.Add(time.Hour).Unix())
	src := &net.UDPAddr{IP: net.IPv4(192, 0, 2, 1), Port: 12345}
	config := h.turnServerConfig(func() time.Time { return now.Add(2 * time.Hour) })
	config.EventHandler.OnAllocationCreated(src, nil, "UDP", username, "rdpplus", nil, 0)
	defer config.EventHandler.OnAllocationDeleted(src, nil, "UDP", username, "rdpplus")
	for _, test := range []struct {
		name, user, realm string
		addr              net.Addr
		want              bool
	}{
		{"same allocation", username, "rdpplus", src, true},
		{"different source port", username, "rdpplus", &net.UDPAddr{IP: src.IP, Port: 12346}, false},
		{"different transport", username, "rdpplus", &net.TCPAddr{IP: src.IP, Port: src.Port}, false},
		{"different source address", username, "rdpplus", &net.UDPAddr{IP: net.IPv4(192, 0, 2, 2), Port: src.Port}, false},
		{"different role", fmt.Sprintf("%d:room:client", now.Add(time.Hour).Unix()), "rdpplus", src, false},
		{"different room", fmt.Sprintf("%d:other:host", now.Add(time.Hour).Unix()), "rdpplus", src, false},
		{"different credential", fmt.Sprintf("%d:room:host", now.Add(time.Hour-time.Second).Unix()), "rdpplus", src, false},
		{"wrong realm", username, "other", src, false},
		{"nil source", username, "rdpplus", nil, false},
		{"future timestamp", fmt.Sprintf("%d:room:host", now.Add(24*time.Hour).Unix()), "rdpplus", src, false},
	} {
		t.Run(test.name, func(t *testing.T) {
			if _, ok := config.AuthHandler(test.user, test.realm, test.addr); ok != test.want {
				t.Fatalf("authorized=%v want=%v", ok, test.want)
			}
		})
	}
	if config.QuotaHandler(username, "rdpplus", src) {
		t.Fatal("renewal exception admitted a new allocation")
	}
}

// Explicit release check against our deployed server, using a separate room and
// an 8-second credential minted with the existing local server secret. Never
// prints credentials, changes the service clock, or touches user sessions.
func TestPublicTURNRealCredentialExpiry(t *testing.T) {
	if os.Getenv("RDPPLUS_VERIFY_PUBLIC_TURN_EXPIRY") != "1" {
		t.Skip("opt-in public release check")
	}
	readJSON := func(path string, value any) {
		t.Helper()
		data, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		if err := json.Unmarshal(data, value); err != nil {
			t.Fatal(err)
		}
	}
	var config enrollmentConfig
	var private publicConfig
	readJSON("../../output/server/public-server.json", &config)
	readJSON("../../output/server/server.json", &private)
	remote, err := newPinnedRemote(config)
	if err != nil {
		t.Fatal(err)
	}
	defer remote.client.CloseIdleConnections()
	endpoint, err := url.Parse(config.Server)
	if err != nil {
		t.Fatal(err)
	}
	signer := &publicHub{config: private}
	for _, network := range []string{"udp", "tcp"} {
		t.Run(network, func(t *testing.T) {
			call := func(method, path, token, body string, want int) string {
				t.Helper()
				code, reply, err := remote.request(method, path, token, body)
				if err != nil || code != want {
					t.Fatalf("public %s status=%d want=%d transport_error=%v", method, code, want, err != nil)
				}
				return reply
			}
			body, _ := json.Marshal(map[string]string{"clientToken": clientCapability(secret())})
			var registered registration
			if err := json.Unmarshal([]byte(call("POST", "/v1/register", config.EnrollmentToken, string(body), 201)), &registered); err != nil {
				t.Fatal(err)
			}
			query := "?room=" + url.QueryEscape(registered.Room)
			defer call("DELETE", "/h/v1/unregister"+query, registered.HostToken, "", 204)
			var ice iceConfig
			if err := json.Unmarshal([]byte(call("GET", "/h/v1/ice"+query, registered.HostToken, "", 200)), &ice); err != nil {
				t.Fatal(err)
			}
			if signer.turnPassword(ice.Username) != ice.Password {
				t.Fatal("local signing material does not match deployed service")
			}
			fields := strings.Split(ice.Username, ":")
			serverExpiry, err := strconv.ParseInt(fields[0], 10, 64)
			if err != nil {
				t.Fatal(err)
			}
			expiry := serverExpiry - int64((3*time.Hour)/time.Second) + 8
			username := fmt.Sprintf("%d:%s:host", expiry, registered.Room)
			address := net.JoinHostPort(endpoint.Hostname(), strconv.Itoa(private.TurnPort))
			open := func() *turnTestSocket {
				t.Helper()
				conn, err := net.DialTimeout(network+"4", address, 4*time.Second)
				if err != nil {
					t.Fatal(err)
				}
				t.Cleanup(func() { conn.Close() })
				s := &turnTestSocket{t: t, conn: conn, username: username, password: signer.turnPassword(username)}
				challenge := s.request(stun.MethodAllocate, false)
				if err := s.nonce.GetFrom(challenge); err != nil {
					t.Fatal(err)
				}
				return s
			}
			transport := stun.RawAttribute{Type: stun.AttrRequestedTransport, Value: []byte{17, 0, 0, 0}}
			socket := open()
			requireTurnClass(t, socket.request(stun.MethodAllocate, true, transport, turnLifetime(60)), stun.ClassSuccessResponse)
			defer socket.request(stun.MethodRefresh, true, turnLifetime(0))
			wait := time.Until(time.Unix(expiry+3, 0))
			if wait < 0 || wait > 20*time.Second {
				t.Fatal("local/server time skew prevents bounded expiry check")
			}
			time.Sleep(wait)
			// Refresh the room lease separately; the TURN username stays expired.
			call("PUT", "/h/v1/lease"+query, registered.HostToken, "", 204)
			requireTurnClass(t, socket.request(stun.MethodRefresh, true, turnLifetime(60)), stun.ClassSuccessResponse)
			peer := turnTestPeer{IP: net.IPv4(192, 0, 2, 1), Port: 9999}
			requireTurnClass(t, socket.request(stun.MethodCreatePermission, true, peer), stun.ClassSuccessResponse)
			requireTurnClass(t, socket.request(stun.MethodChannelBind, true, peer,
				stun.RawAttribute{Type: stun.AttrChannelNumber, Value: []byte{0x40, 0, 0, 0}}), stun.ClassSuccessResponse)
			fresh := open()
			requireTurnClass(t, fresh.request(stun.MethodAllocate, true, transport), stun.ClassErrorResponse)
			t.Log("PASS: deployed server renewed an existing allocation after real credential expiry and rejected a new allocation")
		})
	}
}

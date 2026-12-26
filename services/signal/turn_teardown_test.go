package main

import (
	"encoding/json"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/pion/stun/v3"
	"github.com/pion/turn/v4"
)

func TestTurnPoolAndEndpointValidation(t *testing.T) {
	t.Setenv("RDPPLUS_MAX_TURN_ALLOCATIONS", "128")
	dir := t.TempDir()
	if err := initializePublic(dir, "203.0.113.10"); err != nil {
		t.Fatal(err)
	}
	data, err := os.ReadFile(filepath.Join(dir, "server.json"))
	if err != nil {
		t.Fatal(err)
	}
	var cfg publicConfig
	if json.Unmarshal(data, &cfg) != nil || cfg.RelayMin != 50000 || cfg.RelayMax != 50255 || cfg.validate() != nil {
		t.Fatal("default TURN pool does not cover the configured quota")
	}
	cfg.RelayMax = 50063
	if cfg.validate() == nil {
		t.Fatal("accepted a pool smaller than the quota")
	}
	cfg.RelayMax = 50127
	cfg.RelayEndpoint = "203.0.113.1:3478"
	if err := cfg.validate(); err != nil {
		t.Fatal(err)
	}
	for _, value := range []string{"[2001:db8::4]:3478", "[::ffff:192.0.2.1]:3478"} {
		cfg.RelayEndpoint = value
		if err := cfg.validate(); err == nil || !strings.Contains(err.Error(), "IPv4") {
			t.Fatal("unsupported endpoint accepted or unclear error")
		}
	}
}

func TestTurnRoomTeardownReleasesSockets(t *testing.T) {
	for _, network := range []string{"udp", "tcp"} {
		t.Run(network, func(t *testing.T) {
			t.Setenv("RDPPLUS_MAX_TURN_ALLOCATIONS", "1")
			room := secret()
			h := &publicHub{config: publicConfig{TurnSecret: secret()}, rooms: map[string]*publicRoom{room: {expires: time.Now().Add(time.Hour)}}}
			cfg := h.turnServerConfig(time.Now)
			gen := h.trackTurnSockets(&turn.RelayAddressGeneratorStatic{RelayAddress: net.IPv4(127, 0, 0, 1), Address: "127.0.0.1"})
			var address string
			if network == "udp" {
				pc, err := net.ListenPacket("udp4", "127.0.0.1:0")
				if err != nil {
					t.Fatal(err)
				}
				defer pc.Close()
				address = pc.LocalAddr().String()
				cfg.PacketConnConfigs = []turn.PacketConnConfig{{PacketConn: pc, RelayAddressGenerator: gen}}
			} else {
				ln, err := net.Listen("tcp4", "127.0.0.1:0")
				if err != nil {
					t.Fatal(err)
				}
				defer ln.Close()
				address = ln.Addr().String()
				cfg.ListenerConfigs = []turn.ListenerConfig{{Listener: ln, RelayAddressGenerator: gen}}
			}
			server, err := turn.NewServer(cfg)
			if err != nil {
				t.Fatal(err)
			}
			defer server.Close()
			conn, err := net.Dial(network+"4", address)
			if err != nil {
				t.Fatal(err)
			}
			defer conn.Close()
			username := fmt.Sprintf("%d:%s:client", time.Now().Add(time.Hour).Unix(), room)
			s := &turnTestSocket{t: t, conn: conn, username: username, password: h.turnPassword(username)}
			if err := s.nonce.GetFrom(s.request(stun.MethodAllocate, false)); err != nil {
				t.Fatal(err)
			}
			transport := stun.RawAttribute{Type: stun.AttrRequestedTransport, Value: []byte{17, 0, 0, 0}}
			reply := s.request(stun.MethodAllocate, true, transport, turnLifetime(600))
			requireTurnClass(t, reply, stun.ClassSuccessResponse)
			var addr stun.XORMappedAddress
			if err := addr.GetFromAs(reply, stun.AttrXORRelayedAddress); err != nil {
				t.Fatal(err)
			}
			h.revokeRoom(room)
			h.turnMu.Lock()
			remaining := len(h.turnAllocations) + len(h.turnPending)
			h.turnMu.Unlock()
			if remaining != 0 {
				t.Fatal("room still consuming quota")
			}
			rebound, err := net.ListenUDP("udp4", &net.UDPAddr{IP: addr.IP, Port: addr.Port})
			if err != nil {
				t.Fatal("relay port still in use after teardown")
			}
			rebound.Close()
			deadline := time.Now().Add(2 * time.Second)
			for server.AllocationCount() != 0 && time.Now().Before(deadline) {
				time.Sleep(time.Millisecond)
			}
			if server.AllocationCount() != 0 {
				t.Fatal("Pion retained revoked allocation")
			}
		})
	}
}

func TestTurnLateAllocationCannotJoinReusedRoom(t *testing.T) {
	id := secret()
	h := &publicHub{rooms: map[string]*publicRoom{id: {expires: time.Now().Add(time.Hour)}}}
	cfg := h.turnServerConfig(time.Now)
	gen := h.trackTurnSockets(&turn.RelayAddressGeneratorStatic{RelayAddress: net.IPv4(127, 0, 0, 1), Address: "127.0.0.1"})
	if err := gen.Validate(); err != nil {
		t.Fatal(err)
	}
	src := &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 10001}
	user := fmt.Sprintf("%d:%s:host", time.Now().Add(time.Hour).Unix(), id)
	if !cfg.QuotaHandler(user, "rdpplus", src) {
		t.Fatal("no reservation")
	}
	conn, addr, err := gen.AllocatePacketConn("udp4", 0)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	h.revokeRoom(id)
	h.rooms[id] = &publicRoom{expires: time.Now().Add(time.Hour)}
	cfg.EventHandler.OnAllocationCreated(src, nil, "UDP", user, "rdpplus", addr, 0)
	if _, err = conn.WriteTo([]byte{1}, src); err == nil || len(h.turnAllocations) != 0 || len(h.turnPending) != 0 {
		t.Fatal("late socket or quota survived teardown")
	}
}

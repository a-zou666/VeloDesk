package main

import (
	"log"
	"net"
	"strings"
	"sync"
	"time"

	"github.com/pion/turn/v4"
)

// Pion supplies the same relay address object to OnAllocationCreated that
// AllocatePacketConn returned. Key by identity, not port (ports are reused).
type turnSocketGenerator struct {
	turn.RelayAddressGenerator
	hub *publicHub
}

func (h *publicHub) trackTurnSockets(g turn.RelayAddressGenerator) turn.RelayAddressGenerator {
	return &turnSocketGenerator{RelayAddressGenerator: g, hub: h}
}

type turnRelaySocket struct {
	net.PacketConn
	hub  *publicHub
	addr net.Addr
	room *publicRoom
	key  turnAllocationKey
	once sync.Once
}

func (g *turnSocketGenerator) AllocatePacketConn(network string, port int) (net.PacketConn, net.Addr, error) {
	conn, addr, err := g.RelayAddressGenerator.AllocatePacketConn(network, port)
	if err != nil {
		return nil, nil, err
	}
	socket := &turnRelaySocket{PacketConn: conn, hub: g.hub, addr: addr}
	g.hub.turnSockets.Store(addr, socket)
	return socket, addr, nil
}

func (s *turnRelaySocket) Close() (err error) {
	s.once.Do(func() {
		// Also forget temporary EVEN-PORT probes which never get a callback.
		h := s.hub
		h.turnSockets.CompareAndDelete(s.addr, s)
		h.turnMu.Lock()
		if h.turnAllocations[s.key] == s {
			delete(h.turnAllocations, s.key)
		}
		h.turnMu.Unlock()
		err = s.PacketConn.Close()
	})
	return err
}

func closeTurnSocket(s *turnRelaySocket) {
	// Closing the UDP socket wakes Pion's packet handler, which deletes the
	// allocation and calls Close again. Never hold turnMu across that call.
	if err := s.Close(); err != nil {
		log.Printf("TURN relay socket close failed: %v", err)
	}
}

// Called under hub.mu. An allocation finishing after revocation has no
// reservation for this room instance and is closed by OnAllocationCreated.
func (h *publicHub) releaseTurnRoom(room *publicRoom) {
	var sockets []*turnRelaySocket
	h.turnMu.Lock()
	for src, pending := range h.turnPending {
		if pending == room {
			delete(h.turnPending, src)
		}
	}
	for key, socket := range h.turnAllocations {
		if socket != nil && socket.room == room {
			delete(h.turnAllocations, key)
			sockets = append(sockets, socket)
		}
	}
	h.turnMu.Unlock()
	for _, socket := range sockets {
		closeTurnSocket(socket)
	}
}

// The public server has one UDP and one TCP listener on the same port. Include
// the transport so an allocation cannot authorize an unrelated TCP/UDP socket.
type turnAllocationKey struct {
	network, address, username string
}

func turnSource(src net.Addr, username string) turnAllocationKey {
	if src == nil {
		return turnAllocationKey{username: username}
	}
	return turnAllocationKey{src.Network(), src.String(), username}
}

func (h *publicHub) turnServerConfig(now func() time.Time) turn.ServerConfig {
	// Pion checks quota before opening the relay socket. Reserve the slot
	// under turnMu so concurrent TCP and UDP listeners share one hard limit.
	// Each source is handled serially, and the error hook has no username.
	h.turnMu.Lock()
	if h.turnPending == nil {
		h.turnPending = make(map[turnAllocationKey]*publicRoom)
		h.turnAllocations = make(map[turnAllocationKey]*turnRelaySocket)
	}
	h.turnMu.Unlock()
	return turn.ServerConfig{
		Realm: "rdpplus",
		AuthHandler: func(username, realm string, src net.Addr) ([]byte, bool) {
			return h.turnAuthAt(username, realm, src, now())
		},
		QuotaHandler: func(username, realm string, src net.Addr) bool {
			at := now()
			expires, room := h.turnCredential(username, realm, at)
			// Runs for new allocations, after authentication. Never let the
			// renewal exception authorize a new allocation with an old credential.
			if room == nil || expires <= at.Unix() {
				return false
			}
			source := turnSource(src, "")
			h.mu.Lock()
			defer h.mu.Unlock()
			if h.rooms[strings.Split(username, ":")[1]] != room {
				return false
			}
			h.turnMu.Lock()
			defer h.turnMu.Unlock()
			if h.turnPending[source] != nil || len(h.turnAllocations)+len(h.turnPending) >= maxTurnAllocations() {
				return false
			}
			h.turnPending[source] = room
			return true
		},
		EventHandler: turn.EventHandler{
			OnAllocationCreated: func(src, _ net.Addr, _ string, username, _ string, addr net.Addr, _ int) {
				raw, _ := h.turnSockets.LoadAndDelete(addr)
				socket, _ := raw.(*turnRelaySocket)
				key, source := turnSource(src, username), turnSource(src, "")
				h.mu.Lock()
				h.turnMu.Lock()
				room := h.turnPending[source]
				delete(h.turnPending, source)
				if socket != nil && (room == nil || h.rooms[strings.Split(username, ":")[1]] != room || !time.Now().Before(room.expires)) {
					h.turnMu.Unlock()
					h.mu.Unlock()
					closeTurnSocket(socket)
					return
				}
				if socket != nil {
					socket.room, socket.key = room, key
				}
				h.turnAllocations[key] = socket
				h.turnMu.Unlock()
				h.mu.Unlock()
			},
			OnAllocationDeleted: func(src, _ net.Addr, _ string, username, _ string) {
				h.turnMu.Lock()
				defer h.turnMu.Unlock()
				// Tracked sockets remove themselves by identity on close. A late
				// callback must not remove a new allocation on the same source.
				key := turnSource(src, username)
				if h.turnAllocations[key] == nil {
					delete(h.turnAllocations, key)
				}
			},
			OnAllocationError: func(src, _ net.Addr, _, _ string) {
				h.turnMu.Lock()
				defer h.turnMu.Unlock()
				delete(h.turnPending, turnSource(src, ""))
			},
		},
	}
}

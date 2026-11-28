package main

import (
	"net"
	"sync/atomic"
	"time"

	"github.com/pion/turn/v4"
)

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
	var allocations atomic.Int32
	return turn.ServerConfig{
		Realm: "rdpplus",
		AuthHandler: func(username, realm string, src net.Addr) ([]byte, bool) {
			return h.turnAuthAt(username, realm, src, now())
		},
		QuotaHandler: func(username, realm string, _ net.Addr) bool {
			at := now()
			expires, ok := h.turnCredentialExpiry(username, realm, at)
			// Runs for new allocations, after authentication. Never let the
			// renewal exception authorize a new allocation with an old credential.
			return ok && expires > at.Unix() && allocations.Load() < 32
		},
		EventHandler: turn.EventHandler{
			OnAllocationCreated: func(src, _ net.Addr, _ string, username, _ string, _ net.Addr, _ int) {
				allocations.Add(1)
				h.turnMu.Lock()
				defer h.turnMu.Unlock()
				if h.turnAllocations == nil {
					h.turnAllocations = make(map[turnAllocationKey]struct{})
				}
				h.turnAllocations[turnSource(src, username)] = struct{}{}
			},
			OnAllocationDeleted: func(src, _ net.Addr, _ string, username, _ string) {
				allocations.Add(-1)
				h.turnMu.Lock()
				defer h.turnMu.Unlock()
				delete(h.turnAllocations, turnSource(src, username))
			},
		},
	}
}

package main

import (
	"net"
	"net/netip"
)

// A route is immutable after publication. The endpoint pointers refer to
// stable pair slots, while dest and conn are copied at bind/rebind time.
type rdptRoute struct {
	pair    *relayPair
	from    *relayEnd
	to      *relayEnd
	conn    net.PacketConn
	udpConn *net.UDPConn
	dest    netip.AddrPort
}

type rdptRouteSnapshot struct {
	byAddr map[netip.AddrPort]*rdptRoute
}

func (r *rdptRelay) publishRoutesLocked() {
	routes := make(map[netip.AddrPort]*rdptRoute, len(r.byAddr))
	for addr, pair := range r.byAddr {
		if pair == nil {
			continue
		}
		for i, from := range pair.ends {
			if from == nil || from.addr != addr {
				continue
			}
			to := pair.ends[1-i]
			if to == nil || !to.addr.IsValid() {
				routes[addr] = &rdptRoute{pair: pair, from: from}
				continue
			}
			to.mu.Lock()
			conn, udpConn, dest := to.conn, to.udpConn, to.addr
			to.mu.Unlock()
			routes[addr] = &rdptRoute{pair: pair, from: from, to: to, conn: conn, udpConn: udpConn, dest: dest}
		}
	}
	r.routes.Store(&rdptRouteSnapshot{byAddr: routes})
}

func (r *rdptRelay) routeFor(addr netip.AddrPort) *rdptRoute {
	snapshot := r.routes.Load()
	if snapshot == nil {
		r.mu.Lock()
		if snapshot = r.routes.Load(); snapshot == nil {
			r.publishRoutesLocked()
			snapshot = r.routes.Load()
		}
		r.mu.Unlock()
	}
	// A miss is authoritative. Reading byAddr here would race with a rebind.
	return snapshot.byAddr[addr]
}

func (r *rdptRelay) revokeRoom(room string) {
	if room == "" {
		return
	}
	r.mu.Lock()
	defer r.mu.Unlock()
	for _, pair := range r.pairs {
		if pair.room != room {
			continue
		}
		for _, end := range pair.ends {
			if end != nil && r.byAddr[end.addr] == pair {
				delete(r.byAddr, end.addr)
			}
		}
		r.removePairLocked(pair)
	}
	r.publishRoutesLocked()
}

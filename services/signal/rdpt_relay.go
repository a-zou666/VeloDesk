package main

// RDPT relay (protocol: core/include/rdpplus/rdpt/relay.hpp). It shares the TURN UDP port:
// datagrams starting with 0xA5 (relay control) or 0xD7 (sealed RDPT envelope) are handled
// here, everything else (STUN, TURN ChannelData) goes on to the TURN server unchanged, so the
// relay needs no extra port in the cloud firewall. Only the two ends of one room, proven by
// the room's TURN credentials, can join a pair; the relay forwards envelopes it cannot read.

import (
	"crypto/hmac"
	"crypto/sha1"
	"encoding/binary"
	"log"
	"net"
	"net/netip"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

const (
	relayMagic        = 0xA5
	envelopeMagic     = 0xD7
	relayVersion      = 1
	relayBind         = 1
	relayBound        = 2
	relayRefused      = 3
	relayRoleHost     = 1
	relayRoleClient   = 2
	refuseAuth        = 1
	refuseCapacity    = 2
	refuseMismatch    = 3
	relayEndIdle      = 30 * time.Second
	relayMaxPairs     = 256
	relayPairsPerRoom = 4
	// Per pair and direction.
	relayRateBytes  = 50_000_000 / 8
	relayBurstBytes = 2_500_000
)

// relayCredentials checks a TURN username and returns its password, room and role.
type relayCredentials func(username string, now time.Time) (password, room string, role byte, expired, ok bool)

type relayEnd struct {
	mu       sync.Mutex
	conn     net.PacketConn
	udpConn  *net.UDPConn
	addr     netip.AddrPort
	nonce    uint64
	seen     time.Time
	username string
	tokens   float64
	filled   time.Time
}

type relayPair struct {
	token [16]byte
	room  string
	ends  [2]*relayEnd // index role-1
}

type rdptRelay struct {
	mu                  sync.RWMutex
	creds               relayCredentials
	now                 func() time.Time
	pairs               map[[16]byte]*relayPair
	byAddr              map[netip.AddrPort]*relayPair
	pairCount           atomic.Int64
	lastSweep           time.Time
	forwarded           atomic.Uint64
	dropped             atomic.Uint64
	bucketDropped       atomic.Uint64
	lastLog             atomic.Int64
	lastLoggedForwarded atomic.Uint64
	lastLoggedDropped   atomic.Uint64
}

func newRdptRelay(creds relayCredentials, now func() time.Time) *rdptRelay {
	return &rdptRelay{creds: creds, now: now, pairs: map[[16]byte]*relayPair{}, byAddr: map[netip.AddrPort]*relayPair{}}
}

func relayAddr(addr net.Addr) (netip.AddrPort, bool) {
	u, ok := addr.(*net.UDPAddr)
	if !ok {
		return netip.AddrPort{}, false
	}
	ap := u.AddrPort()
	return netip.AddrPortFrom(ap.Addr().Unmap(), ap.Port()), ap.IsValid()
}

func relayReply(kind, role byte, token [16]byte, value byte) []byte {
	out := []byte{relayMagic, relayVersion, kind, role}
	out = append(out, token[:]...)
	return append(out, value)
}

// handle takes one datagram that arrived on conn; false means it is not RDPT traffic.
func (r *rdptRelay) handle(conn net.PacketConn, from net.Addr, p []byte) bool {
	if len(p) == 0 || (p[0] != relayMagic && p[0] != envelopeMagic) {
		return false
	}
	addr, ok := relayAddr(from)
	if !ok {
		return true
	}
	if p[0] == relayMagic {
		if reply := r.bind(conn, addr, p); reply != nil {
			conn.WriteTo(reply, net.UDPAddrFromAddrPort(addr))
		}
		return true
	}
	r.forward(addr, p)
	return true
}

func (r *rdptRelay) bind(conn net.PacketConn, addr netip.AddrPort, p []byte) []byte {
	// u8 magic | u8 version | u8 type | u8 role | token 16 | u64 nonce | u8 ulen | username | mac 20
	if len(p) < 29+20 || p[1] != relayVersion || p[2] != relayBind || (p[3] != relayRoleHost && p[3] != relayRoleClient) {
		return nil
	}
	role := p[3]
	var token [16]byte
	copy(token[:], p[4:20])
	nonce := binary.LittleEndian.Uint64(p[20:28])
	ulen := int(p[28])
	if ulen == 0 || len(p) != 29+ulen+20 {
		return nil
	}
	username := string(p[29 : 29+ulen])
	now := r.now()
	password, room, userRole, expired, ok := r.creds(username, now)
	if !ok || userRole != role {
		return relayReply(relayRefused, role, token, refuseAuth)
	}
	mac := hmac.New(sha1.New, []byte(password))
	mac.Write(p[:29+ulen])
	if !hmac.Equal(mac.Sum(nil), p[29+ulen:]) {
		return relayReply(relayRefused, role, token, refuseAuth)
	}
	r.mu.Lock()
	defer r.mu.Unlock()
	r.sweep(now)
	pair := r.pairs[token]
	if pair == nil {
		if expired {
			return relayReply(relayRefused, role, token, refuseAuth)
		}
		perRoom := 0
		for _, other := range r.pairs {
			if other.room == room {
				perRoom++
			}
		}
		if len(r.pairs) >= relayMaxPairs || perRoom >= relayPairsPerRoom {
			return relayReply(relayRefused, role, token, refuseCapacity)
		}
		pair = &relayPair{token: token, room: room}
		r.pairs[token] = pair
		r.pairCount.Add(1)
	}
	if pair.room != room {
		return relayReply(relayRefused, role, token, refuseMismatch)
	}
	end := pair.ends[role-1]
	if end != nil {
		// Replays and reordering never move an end; an expired credential may only refresh the same slot.
		if nonce <= end.nonce {
			return nil
		}
		if expired && end.username != username {
			return relayReply(relayRefused, role, token, refuseAuth)
		}
	} else if expired {
		return relayReply(relayRefused, role, token, refuseAuth)
	} else {
		end = &relayEnd{tokens: relayBurstBytes, filled: now}
		pair.ends[role-1] = end
	}
	if end.addr.IsValid() && end.addr != addr && r.byAddr[end.addr] == pair {
		delete(r.byAddr, end.addr)
	}
	if old := r.byAddr[addr]; old != nil && old != pair {
		// One address belongs to one end; a NAT reusing it for a new attempt takes it over.
		for i, e := range old.ends {
			if e != nil && e.addr == addr {
				old.ends[i] = nil
			}
		}
	}
	end.mu.Lock()
	udpConn, _ := conn.(*net.UDPConn)
	end.conn, end.udpConn, end.addr, end.nonce, end.seen, end.username = conn, udpConn, addr, nonce, now, username
	end.mu.Unlock()
	r.byAddr[addr] = pair
	other := pair.ends[2-role]
	var peer byte
	if other != nil {
		peer = 1
	}
	return relayReply(relayBound, role, token, peer)
}

func (r *rdptRelay) forward(addr netip.AddrPort, p []byte) {
	r.mu.RLock()
	pair := r.byAddr[addr]
	var from, to *relayEnd
	if pair != nil {
		for i, e := range pair.ends {
			if e != nil && e.addr == addr {
				from, to = e, pair.ends[1-i]
			}
		}
	}
	if from == nil || to == nil {
		r.mu.RUnlock()
		r.dropped.Add(1)
		r.maybeLogStats()
		return
	}
	conn, udpConn, dest := to.conn, to.udpConn, to.addr
	r.mu.RUnlock()
	now := r.now()
	from.mu.Lock()
	from.seen = now
	// Token bucket per sending end: a relay is shared, one pair must not take it all.
	from.tokens += now.Sub(from.filled).Seconds() * relayRateBytes
	if from.tokens > relayBurstBytes {
		from.tokens = relayBurstBytes
	}
	from.filled = now
	if from.tokens < float64(len(p)) {
		from.mu.Unlock()
		r.dropped.Add(1)
		r.bucketDropped.Add(1)
		r.maybeLogStats()
		return
	}
	from.tokens -= float64(len(p))
	from.mu.Unlock()
	r.forwarded.Add(1)
	if udpConn != nil {
		_, _ = udpConn.WriteToUDPAddrPort(p, dest)
	} else {
		_, _ = conn.WriteTo(p, net.UDPAddrFromAddrPort(dest))
	}
	r.maybeLogStats()
}

func (r *rdptRelay) sweep(now time.Time) {
	if now.Sub(r.lastSweep) < time.Second {
		return
	}
	r.lastSweep = now
	for token, pair := range r.pairs {
		alive := false
		for i, e := range pair.ends {
			if e == nil {
				continue
			}
			e.mu.Lock()
			seen := e.seen
			e.mu.Unlock()
			if now.Sub(seen) > relayEndIdle {
				if r.byAddr[e.addr] == pair {
					delete(r.byAddr, e.addr)
				}
				pair.ends[i] = nil
				continue
			}
			alive = true
		}
		if !alive {
			delete(r.pairs, token)
			r.pairCount.Add(-1)
		}
	}
}

func (r *rdptRelay) stats() (pairs int, forwarded, dropped, bucketDropped uint64) {
	pairs = int(r.pairCount.Load())
	return pairs, r.forwarded.Load(), r.dropped.Load(), r.bucketDropped.Load()
}

func (r *rdptRelay) maybeLogStats() {
	forwarded, dropped := r.forwarded.Load(), r.dropped.Load()
	if forwarded == r.lastLoggedForwarded.Load() && dropped == r.lastLoggedDropped.Load() {
		return
	}
	now := time.Now().UnixNano()
	lastLog := r.lastLog.Load()
	if lastLog != 0 && now-lastLog < int64(30*time.Second) {
		return
	}
	if !r.lastLog.CompareAndSwap(lastLog, now) {
		return
	}
	pairs := r.pairCount.Load()
	log.Printf("RDPT_RELAY pairs=%d forwarded=%d dropped=%d bucket_dropped=%d", pairs, forwarded, dropped, r.bucketDropped.Load())
	r.lastLoggedForwarded.Store(forwarded)
	r.lastLoggedDropped.Store(dropped)
}

// relayDemux hands RDPT datagrams to the relay and everything else to the TURN server.
type relayDemux struct {
	net.PacketConn
	relay *rdptRelay
}

func (d *relayDemux) ReadFrom(p []byte) (int, net.Addr, error) {
	for {
		n, addr, err := d.PacketConn.ReadFrom(p)
		if err != nil || n == 0 || !d.relay.handle(d.PacketConn, addr, p[:n]) {
			return n, addr, err
		}
	}
}

// serveRelayOnly runs the relay on a socket TURN does not use (the IPv6 entry).
func serveRelayOnly(conn net.PacketConn, relay *rdptRelay) {
	buffer := make([]byte, 2048)
	for {
		n, addr, err := conn.ReadFrom(buffer)
		if err != nil {
			if ne, ok := err.(net.Error); ok && ne.Timeout() {
				continue
			}
			return
		}
		relay.handle(conn, addr, buffer[:n])
	}
}

// relayCredentialsFor checks TURN usernames "expiry:room:role" like the TURN server does.
func (h *publicHub) relayCredentials(username string, now time.Time) (string, string, byte, bool, bool) {
	expires, ok := h.turnCredentialExpiry(username, "rdpplus", now)
	if !ok {
		return "", "", 0, false, false
	}
	fields := strings.Split(username, ":")
	role := byte(relayRoleClient)
	if fields[2] == "host" {
		role = relayRoleHost
	}
	return h.turnPassword(username), fields[1], role, expires <= now.Unix(), true
}

// rdptRelayAddresses is what /v1/ice advertises: the TURN port on the IPv4 address and, when
// configured, on the IPv6 address.
func rdptRelayAddresses(c publicConfig) []string {
	out := []string{netip.AddrPortFrom(netip.MustParseAddr(c.PublicIP), uint16(c.TurnPort)).String()}
	if c.PublicIPv6 != "" {
		if a, err := netip.ParseAddr(c.PublicIPv6); err == nil && a.Is6() {
			out = append(out, netip.AddrPortFrom(a, uint16(c.TurnPort)).String())
		}
	}
	return out
}

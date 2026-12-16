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
	"fmt"
	"log"
	"net"
	"net/netip"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

const (
	relayMagic      = 0xA5
	envelopeMagic   = 0xD7
	relayVersion    = 1
	relayBind       = 1
	relayBound      = 2
	relayRefused    = 3
	relayRoleHost   = 1
	relayRoleClient = 2
	refuseAuth      = 1
	refuseCapacity  = 2
	refuseMismatch  = 3
	// RDPT sends authenticated link heartbeats while a session is idle. Keep a
	// full heartbeat interval of slack so scheduling pauses do not evict a pair.
	relayEndIdle      = 45 * time.Second
	relayMaxPairs     = 256
	relayPairsPerRoom = 4
	// Per pair and direction.
	relayRateBytes      = 50_000_000 / 8
	relayBurstBytes     = 2_500_000
	relayCtrlBurstBytes = 0.25 * relayBurstBytes
	relayCtrlRateBytes  = 0.15 * relayRateBytes
)

// relayCredentials checks a TURN username and returns its password, room and role.
type relayCredentials func(username string, now time.Time) (password, room string, role byte, expired, ok bool)

type relayEnd struct {
	mu         sync.Mutex
	conn       net.PacketConn
	udpConn    *net.UDPConn
	addr       netip.AddrPort
	nonce      uint64
	seen       time.Time
	username   string
	tokens     float64
	ctrlTokens float64
	filled     time.Time
}

type relayPair struct {
	token [16]byte
	room  string
	ends  [2]*relayEnd // index role-1
}

type rdptRelay struct {
	mu              sync.RWMutex
	creds           relayCredentials
	now             func() time.Time
	pairs           map[[16]byte]*relayPair
	byAddr          map[netip.AddrPort]*relayPair
	pairCount       atomic.Int64
	lastSweep       time.Time
	sweepCheck      atomic.Int64
	forwarded       atomic.Uint64
	dropped         atomic.Uint64
	forwardedBytes  atomic.Uint64
	droppedBytes    atomic.Uint64
	unpairedDropped atomic.Uint64
	bucketDropped   atomic.Uint64
	writeFailed     atomic.Uint64
	bindWriteFailed atomic.Uint64
	rebindings      atomic.Uint64
	prioForwarded   [4]atomic.Uint64
	prioDropped     [4]atomic.Uint64
	lastLog         atomic.Int64
	lastLoggedBytes atomic.Uint64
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
func (r *rdptRelay) handle(conn net.PacketConn, addr netip.AddrPort, p []byte) bool {
	if len(p) == 0 || (p[0] != relayMagic && p[0] != envelopeMagic) {
		return false
	}
	if !addr.IsValid() {
		return true
	}
	if p[0] == relayMagic {
		if reply := r.bind(conn, addr, p); reply != nil {
			if n, err := conn.WriteTo(reply, net.UDPAddrFromAddrPort(addr)); err != nil || n != len(reply) {
				r.bindWriteFailed.Add(1)
				r.maybeLogStats()
			}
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
	// Replays are common under UDP reordering. Resolve them under a read lock so
	// they never queue behind the writer needed for another endpoint's rebind.
	r.mu.RLock()
	existing := r.pairs[token]
	if existing != nil && existing.room == room {
		end := existing.ends[role-1]
		if end != nil {
			end.mu.Lock()
			replay := nonce <= end.nonce
			end.mu.Unlock()
			if replay {
				r.mu.RUnlock()
				return nil
			}
		}
	}
	r.mu.RUnlock()
	// Most binds update an existing pair. Avoid a global exclusive lock merely
	// to discover that no sweep is due; recheck after taking it before sweeping.
	sweepDue := now.Sub(time.Unix(0, r.sweepCheck.Load())) >= time.Second
	r.mu.Lock()
	defer r.mu.Unlock()
	if sweepDue && now.Sub(r.lastSweep) >= time.Second {
		r.sweep(now)
		r.sweepCheck.Store(now.UnixNano())
	}
	pair := r.pairs[token]
	if pair == nil {
		if expired {
			return relayReply(relayRefused, role, token, refuseAuth)
		}
		// A new attempt may reuse the same NAT mapping as its failed predecessor.
		// Count the old partial pair as freed for admission, then remove it below
		// after the new attempt has passed the room and global limits.
		oldAtAddr := r.byAddr[addr]
		oldPairFreed := false
		if oldAtAddr != nil {
			remaining := oldAtAddr.ends
			for i, e := range remaining {
				if e != nil && e.addr == addr {
					remaining[i] = nil
				}
			}
			oldPairFreed = remaining[0] == nil && remaining[1] == nil
		}
		perRoom := 0
		for _, other := range r.pairs {
			if other.room == room {
				perRoom++
			}
		}
		if (len(r.pairs) >= relayMaxPairs && !oldPairFreed) ||
			(perRoom >= relayPairsPerRoom && !(oldPairFreed && oldAtAddr.room == room)) {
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
		end = &relayEnd{tokens: relayBurstBytes, ctrlTokens: relayCtrlBurstBytes, filled: now}
		pair.ends[role-1] = end
	}
	if end.addr.IsValid() && end.addr != addr && r.byAddr[end.addr] == pair {
		delete(r.byAddr, end.addr)
		r.rebindings.Add(1)
	}
	if old := r.byAddr[addr]; old != nil && old != pair {
		// One address belongs to one end; a NAT reusing it for a new attempt takes it over.
		for i, e := range old.ends {
			if e != nil && e.addr == addr {
				old.ends[i] = nil
			}
		}
		if old.ends[0] == nil && old.ends[1] == nil {
			delete(r.pairs, old.token)
			r.pairCount.Add(-1)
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
	if len(p) < 2 || p[0] != envelopeMagic {
		return
	}
	priority := (p[1] >> 6) & 0x03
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
		r.dropUnpaired(uint64(len(p)))
		return
	}
	// bind holds r.mu exclusively while it updates the transport. Never hold
	// the map lock across the UDP write or serialize the two directions.
	conn, udpConn, dest := to.conn, to.udpConn, to.addr
	r.mu.RUnlock()
	from.mu.Lock()
	now := r.now()
	from.seen = now
	// Token bucket per sending end: a relay is shared, one pair must not take it all.
	elapsed := now.Sub(from.filled)
	if elapsed > 0 {
		from.tokens += elapsed.Seconds() * relayRateBytes
		from.ctrlTokens += elapsed.Seconds() * relayCtrlRateBytes
		from.filled = now
	}
	if from.tokens > relayBurstBytes {
		from.tokens = relayBurstBytes
	}
	if from.ctrlTokens > relayCtrlBurstBytes {
		from.ctrlTokens = relayCtrlBurstBytes
	}
	threshold := float64(len(p))
	shed := from.tokens < threshold
	switch priority {
	case 0:
		// Control traffic has an independent bucket and cannot borrow video
		// capacity, so it can never starve P1 keyframes or T0 base data.
		shed = from.ctrlTokens < threshold
	case 1:
	case 2:
		shed = shed || from.tokens < 0.15*float64(relayBurstBytes)
	case 3:
		shed = shed || from.tokens < 0.40*float64(relayBurstBytes)
	}
	if shed {
		from.mu.Unlock()
		r.dropped.Add(1)
		r.droppedBytes.Add(uint64(len(p)))
		r.bucketDropped.Add(1)
		r.prioDropped[priority].Add(1)
		r.maybeLogStats()
		return
	}
	if priority == 0 {
		from.ctrlTokens -= threshold
	} else {
		from.tokens -= threshold
	}
	from.mu.Unlock()
	var n int
	var err error
	if udpConn != nil {
		n, err = udpConn.WriteToUDPAddrPort(p, dest)
	} else {
		n, err = conn.WriteTo(p, net.UDPAddrFromAddrPort(dest))
	}
	if err != nil || n != len(p) {
		r.dropped.Add(1)
		r.droppedBytes.Add(uint64(len(p)))
		r.writeFailed.Add(1)
	} else {
		r.forwarded.Add(1)
		r.forwardedBytes.Add(uint64(n))
		r.prioForwarded[priority].Add(1)
	}
	r.maybeLogStats()
}

func (r *rdptRelay) dropUnpaired(payloadBytes uint64) {
	r.dropped.Add(1)
	r.droppedBytes.Add(payloadBytes)
	r.unpairedDropped.Add(1)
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
	now := time.Now().UnixNano()
	lastLog := r.lastLog.Load()
	if lastLog != 0 && now-lastLog < int64(30*time.Second) {
		return
	}
	if !r.lastLog.CompareAndSwap(lastLog, now) {
		return
	}
	pairs, forwarded, dropped, bucket := r.stats()
	forwardedBytes, droppedBytes := r.forwardedBytes.Load(), r.droppedBytes.Load()
	payloadMbps := "na"
	if lastLog != 0 {
		seconds := float64(now-lastLog) / float64(time.Second)
		previousBytes := r.lastLoggedBytes.Load()
		payloadMbps = fmt.Sprintf("%.2f", float64(forwardedBytes-previousBytes)*8/seconds/1_000_000)
	}
	r.lastLoggedBytes.Store(forwardedBytes)
	// Aggregate errors without logging endpoint addresses or blocking the
	// shared TURN read loop on one log write per failed datagram. Payload byte
	// rates exclude UDP/IP headers and include RDPT envelopes. The first line
	// establishes the baseline, so it has no meaningful interval rate.
	prioDrops := [4]uint64{}
	anyPrioDrops := false
	for i := range prioDrops {
		prioDrops[i] = r.prioDropped[i].Load()
		anyPrioDrops = anyPrioDrops || prioDrops[i] != 0
	}
	if anyPrioDrops {
		log.Printf("RDPT_RELAY pairs=%d forwarded=%d forwarded_bytes=%d payload_mbps=%s dropped=%d dropped_bytes=%d bucket_dropped=%d priority_dropped=p0:%d,p1:%d,p2:%d,p3:%d unpaired_dropped=%d write_failed=%d bind_write_failed=%d rebindings=%d",
			pairs, forwarded, forwardedBytes, payloadMbps, dropped, droppedBytes, bucket, prioDrops[0], prioDrops[1], prioDrops[2], prioDrops[3], r.unpairedDropped.Load(), r.writeFailed.Load(), r.bindWriteFailed.Load(), r.rebindings.Load())
	} else {
		log.Printf("RDPT_RELAY pairs=%d forwarded=%d forwarded_bytes=%d payload_mbps=%s dropped=%d dropped_bytes=%d bucket_dropped=%d unpaired_dropped=%d write_failed=%d bind_write_failed=%d rebindings=%d",
			pairs, forwarded, forwardedBytes, payloadMbps, dropped, droppedBytes, bucket, r.unpairedDropped.Load(), r.writeFailed.Load(), r.bindWriteFailed.Load(), r.rebindings.Load())
	}
}

// relayDemux hands RDPT datagrams to the relay and everything else to the TURN server.
type relayDemux struct {
	net.PacketConn
	relay *rdptRelay
}

func (d *relayDemux) ReadFrom(p []byte) (int, net.Addr, error) {
	// Keep the high-rate RDPT path in netip form. Only TURN needs a net.Addr.
	if udp, ok := d.PacketConn.(*net.UDPConn); ok {
		for {
			n, addr, err := udp.ReadFromUDPAddrPort(p)
			if err != nil {
				return n, nil, err
			}
			addr = netip.AddrPortFrom(addr.Addr().Unmap(), addr.Port())
			if !d.relay.handle(udp, addr, p[:n]) {
				return n, net.UDPAddrFromAddrPort(addr), nil
			}
		}
	}
	for {
		n, addr, err := d.PacketConn.ReadFrom(p)
		ap, ok := relayAddr(addr)
		if err != nil || !ok || !d.relay.handle(d.PacketConn, ap, p[:n]) {
			return n, addr, err
		}
	}
}

// serveRelayOnly runs the relay on a socket TURN does not use (the IPv6 entry).
func serveRelayOnly(conn *net.UDPConn, relay *rdptRelay) {
	var buf [4096]byte
	for {
		n, addr, err := conn.ReadFromUDPAddrPort(buf[:])
		if err != nil {
			if ne, ok := err.(net.Error); ok && ne.Timeout() {
				continue
			}
			return
		}
		relay.handle(conn, addr, buf[:n])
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

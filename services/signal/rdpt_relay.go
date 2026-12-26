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

// The public server has one RDPT relay. Keeping the pointer here lets the
// signaling broker retire the relay pair for a superseded exchange without
// widening the publicHub ownership boundary.
var activeRdptRelay atomic.Pointer[rdptRelay]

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
	relayMaxDatagram  = 64 << 10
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
	seenNano   atomic.Int64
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

type relayForwardSend struct {
	conn     net.PacketConn
	udpConn  *net.UDPConn
	dest     netip.AddrPort
	packet   []byte
	priority byte
}

type rdptRelay struct {
	mu              sync.RWMutex
	creds           relayCredentials
	now             func() time.Time
	pairs           map[[16]byte]*relayPair
	byAddr          map[netip.AddrPort]*relayPair
	roomPairs       map[string]int
	routes          atomic.Pointer[rdptRouteSnapshot]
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
	eagain          atomic.Uint64
	bindWriteFailed atomic.Uint64
	rebindings      atomic.Uint64
	prioForwarded   [4]atomic.Uint64
	prioDropped     [4]atomic.Uint64
	lastLog         atomic.Int64
	lastLoggedBytes atomic.Uint64
}

func newRdptRelay(creds relayCredentials, now func() time.Time) *rdptRelay {
	r := &rdptRelay{creds: creds, now: now, pairs: map[[16]byte]*relayPair{}, byAddr: map[netip.AddrPort]*relayPair{}, roomPairs: map[string]int{}}
	activeRdptRelay.Store(r)
	return r
}

func defaultRdptRelay() *rdptRelay { return activeRdptRelay.Load() }

// removePairLocked keeps roomPairs limited to rooms with live pairs.
func (r *rdptRelay) removePairLocked(pair *relayPair) {
	delete(r.pairs, pair.token)
	if r.roomPairs[pair.room] <= 1 {
		delete(r.roomPairs, pair.room)
	} else {
		r.roomPairs[pair.room]--
	}
	r.pairCount.Add(-1)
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
		if r.roomPairs == nil {
			r.roomPairs = make(map[string]int)
		}
		perRoom := r.roomPairs[room]
		// Count distinct rooms, not retries within a room. A replacement
		// can reclaim a room slot only if it removes that room's last pair.
		replacesRoom := oldPairFreed && r.roomPairs[oldAtAddr.room] == 1
		replacesPair := oldPairFreed && oldAtAddr.room == room
		if (perRoom == 0 && !replacesRoom && len(r.roomPairs) >= relayRoomLimit()) ||
			(perRoom >= relayPairsPerRoom && !replacesPair) {
			return relayReply(relayRefused, role, token, refuseCapacity)
		}
		pair = &relayPair{token: token, room: room}
		r.pairs[token] = pair
		r.roomPairs[room]++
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
			r.removePairLocked(old)
		}
	}
	end.mu.Lock()
	udpConn, _ := conn.(*net.UDPConn)
	end.conn, end.udpConn, end.addr, end.nonce, end.seen, end.username = conn, udpConn, addr, nonce, now, username
	end.seenNano.Store(now.UnixNano())
	end.mu.Unlock()
	r.byAddr[addr] = pair
	r.publishRoutesLocked()
	other := pair.ends[2-role]
	var peer byte
	if other != nil {
		peer = 1
	}
	return relayReply(relayBound, role, token, peer)
}

func (r *rdptRelay) prepareForward(addr netip.AddrPort, p []byte, out *relayForwardSend) bool {
	if len(p) < 2 || p[0] != envelopeMagic {
		return false
	}
	priority := (p[1] >> 6) & 0x03
	route := r.routeFor(addr)
	if route == nil || route.from == nil || route.to == nil || route.conn == nil || !route.dest.IsValid() {
		r.dropUnpaired(uint64(len(p)))
		return false
	}
	from := route.from
	now := r.now()
	if !from.allowForward(now, priority, len(p)) {
		r.dropped.Add(1)
		r.droppedBytes.Add(uint64(len(p)))
		r.bucketDropped.Add(1)
		r.prioDropped[priority].Add(1)
		return false
	}
	*out = relayForwardSend{conn: route.conn, udpConn: route.udpConn, dest: route.dest, packet: p, priority: priority}
	return true
}

// Refill and debit together, per sending endpoint. No lock spans a socket write.
func (e *relayEnd) allowForward(now time.Time, priority byte, size int) bool {
	e.mu.Lock()
	defer e.mu.Unlock()
	if elapsed := now.Sub(e.filled); elapsed > 0 {
		e.tokens = min(relayBurstBytes, e.tokens+elapsed.Seconds()*relayRateBytes)
		e.ctrlTokens = min(relayCtrlBurstBytes, e.ctrlTokens+elapsed.Seconds()*relayCtrlRateBytes)
		e.filled = now
	}
	if stamp := now.UnixNano(); stamp > e.seenNano.Load() {
		e.seenNano.Store(stamp)
	}
	bucket := &e.tokens
	switch priority {
	case 0:
		// Control traffic cannot borrow capacity from media.
		bucket = &e.ctrlTokens
	case 2:
		if e.tokens < 0.15*relayBurstBytes {
			return false
		}
	case 3:
		if e.tokens < 0.40*relayBurstBytes {
			return false
		}
	}
	if *bucket < float64(size) {
		return false
	}
	*bucket -= float64(size)
	return true
}

func (r *rdptRelay) accountForward(item relayForwardSend, n int, err error) {
	if err != nil || n != len(item.packet) {
		r.dropped.Add(1)
		r.droppedBytes.Add(uint64(len(item.packet)))
		r.writeFailed.Add(1)
		return
	}
	r.forwarded.Add(1)
	r.forwardedBytes.Add(uint64(n))
	r.prioForwarded[item.priority].Add(1)
}

func (r *rdptRelay) forward(addr netip.AddrPort, p []byte) {
	var item relayForwardSend
	if r.prepareForward(addr, p, &item) {
		r.sendForward(item)
	}
}

func (r *rdptRelay) sendForward(item relayForwardSend) {
	var n int
	var err error
	if item.udpConn != nil {
		n, err = item.udpConn.WriteToUDPAddrPort(item.packet, item.dest)
	} else {
		n, err = item.conn.WriteTo(item.packet, net.UDPAddrFromAddrPort(item.dest))
	}
	r.accountForward(item, n, err)
}

func (r *rdptRelay) dropUnpaired(payloadBytes uint64) {
	r.dropped.Add(1)
	r.droppedBytes.Add(payloadBytes)
	r.unpairedDropped.Add(1)
}

func (r *rdptRelay) dropTruncated(payloadBytes uint64) {
	r.dropped.Add(1)
	r.droppedBytes.Add(payloadBytes)
}

func (r *rdptRelay) sweep(now time.Time) {
	if now.Sub(r.lastSweep) < time.Second {
		return
	}
	r.lastSweep = now
	changed := false
	for _, pair := range r.pairs {
		alive := false
		for i, e := range pair.ends {
			if e == nil {
				continue
			}
			seenN := e.seenNano.Load()
			seen := time.Unix(0, seenN)
			if seenN == 0 {
				e.mu.Lock()
				seen = e.seen
				e.mu.Unlock()
			}
			if now.Sub(seen) > relayEndIdle {
				if r.byAddr[e.addr] == pair {
					delete(r.byAddr, e.addr)
				}
				pair.ends[i] = nil
				changed = true
				continue
			}
			alive = true
		}
		if !alive {
			r.removePairLocked(pair)
			changed = true
		}
	}
	if changed {
		r.publishRoutesLocked()
	}
}

func (r *rdptRelay) stats() (pairs int, forwarded, dropped, bucketDropped uint64) {
	pairs = int(r.pairCount.Load())
	return pairs, r.forwarded.Load(), r.dropped.Load(), r.bucketDropped.Load()
}

func (r *rdptRelay) maybeLogStats() {
	// Statistics are emitted by runMaintenance. Keeping this hook as a no-op
	// makes failure paths cheap and preserves the old internal call contract.
}

func (r *rdptRelay) logStats(now time.Time) {
	nowN := now.UnixNano()
	lastLog := r.lastLog.Load()
	if lastLog != 0 && nowN-lastLog < int64(relayStatsInterval()) {
		return
	}
	if !r.lastLog.CompareAndSwap(lastLog, nowN) {
		return
	}
	pairs, forwarded, dropped, bucket := r.stats()
	forwardedBytes, droppedBytes := r.forwardedBytes.Load(), r.droppedBytes.Load()
	payloadMbps := "na"
	if lastLog != 0 {
		seconds := float64(nowN-lastLog) / float64(time.Second)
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
		log.Printf("RDPT_RELAY pairs=%d forwarded=%d forwarded_bytes=%d payload_mbps=%s dropped=%d dropped_bytes=%d bucket_dropped=%d priority_dropped=p0:%d,p1:%d,p2:%d,p3:%d unpaired_dropped=%d write_failed=%d eagain=%d bind_write_failed=%d rebindings=%d",
			pairs, forwarded, forwardedBytes, payloadMbps, dropped, droppedBytes, bucket, prioDrops[0], prioDrops[1], prioDrops[2], prioDrops[3], r.unpairedDropped.Load(), r.writeFailed.Load(), r.eagain.Load(), r.bindWriteFailed.Load(), r.rebindings.Load())
	} else {
		log.Printf("RDPT_RELAY pairs=%d forwarded=%d forwarded_bytes=%d payload_mbps=%s dropped=%d dropped_bytes=%d bucket_dropped=%d unpaired_dropped=%d write_failed=%d eagain=%d bind_write_failed=%d rebindings=%d",
			pairs, forwarded, forwardedBytes, payloadMbps, dropped, droppedBytes, bucket, r.unpairedDropped.Load(), r.writeFailed.Load(), r.eagain.Load(), r.bindWriteFailed.Load(), r.rebindings.Load())
	}
}

// relayDemux hands RDPT datagrams to the relay and everything else to the TURN server.
type relayDemux struct {
	net.PacketConn
	relay  *rdptRelay
	readMu sync.Mutex
	batch  *relayBatchReader
	buf    []byte
}

func (d *relayDemux) ReadFrom(p []byte) (int, net.Addr, error) {
	// Keep the high-rate RDPT path in netip form. Only TURN needs a net.Addr.
	if udp, ok := d.PacketConn.(*net.UDPConn); ok {
		// Serialize access to the reader's buffers, but leave Close and
		// deadlines free to interrupt a blocked read.
		d.readMu.Lock()
		defer d.readMu.Unlock()
		if d.batch == nil && d.buf == nil {
			if relayBatchEnabled() {
				d.batch = newRelayBatchReader(udp, relayBatchSize())
			}
			if d.batch == nil {
				d.buf = make([]byte, relayMaxDatagram)
			}
		}
		if d.batch != nil {
			n, ap, received, err := d.batch.readDemux(d, p)
			if err != nil {
				return n, nil, err
			}
			if received {
				return n, net.UDPAddrFromAddrPort(ap), nil
			}
			d.batch = nil
			d.buf = make([]byte, relayMaxDatagram)
		}
		for {
			n, addr, err := udp.ReadFromUDPAddrPort(d.buf)
			if err != nil {
				return n, nil, err
			}
			addr = netip.AddrPortFrom(addr.Addr().Unmap(), addr.Port())
			if !d.relay.handle(udp, addr, d.buf[:n]) && n <= len(p) {
				return copy(p, d.buf[:n]), net.UDPAddrFromAddrPort(addr), nil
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
	var buf [relayMaxDatagram]byte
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

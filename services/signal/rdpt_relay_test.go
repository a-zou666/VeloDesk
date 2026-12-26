package main

import (
	"bytes"
	"crypto/hmac"
	"crypto/sha1"
	"encoding/binary"
	"encoding/hex"
	"net"
	"net/netip"
	"strings"
	"sync"
	"testing"
	"time"
)

type relayCaptureConn struct{ got chan []byte }

func (c *relayCaptureConn) ReadFrom([]byte) (int, net.Addr, error) { return 0, nil, nil }
func (c *relayCaptureConn) WriteTo(p []byte, _ net.Addr) (int, error) {
	c.got <- append([]byte(nil), p...)
	return len(p), nil
}
func (c *relayCaptureConn) Close() error                     { return nil }
func (c *relayCaptureConn) LocalAddr() net.Addr              { return &net.UDPAddr{} }
func (c *relayCaptureConn) SetDeadline(time.Time) error      { return nil }
func (c *relayCaptureConn) SetReadDeadline(time.Time) error  { return nil }
func (c *relayCaptureConn) SetWriteDeadline(time.Time) error { return nil }

func TestRelayPriorityShedding(t *testing.T) {
	now := time.Unix(1000, 0)
	r := newRdptRelay(nil, func() time.Time { return now })
	a, b := mustAddrPort(t, 51001), mustAddrPort(t, 51002)
	out := &relayCaptureConn{got: make(chan []byte, 8)}
	pair := &relayPair{}
	from := &relayEnd{addr: a, tokens: float64(relayBurstBytes), ctrlTokens: relayCtrlBurstBytes, filled: now}
	to := &relayEnd{addr: b, conn: out}
	pair.ends = [2]*relayEnd{from, to}
	r.byAddr[a] = pair
	for priority := byte(0); priority < 4; priority++ {
		p := []byte{envelopeMagic, priority << 6, 1, 2, 3}
		r.forward(a, p)
		if got := <-out.got; !bytes.Equal(got, p) {
			t.Fatalf("priority %d bytes %x want %x", priority, got, p)
		}
	}
	if len([]byte{envelopeMagic}) != 1 {
		t.Fatal("unreachable")
	}
	r.forward(a, []byte{envelopeMagic}) // truncated header is ignored
	if r.prioForwarded[0].Load() != 1 || r.prioForwarded[1].Load() != 1 || r.prioForwarded[2].Load() != 1 || r.prioForwarded[3].Load() != 1 {
		t.Fatal("priority parsing/forward counters")
	}

	// Directly set levels to isolate each shedding boundary.
	from.mu.Lock()
	from.tokens = .39 * float64(relayBurstBytes)
	from.mu.Unlock()
	r.forward(a, []byte{envelopeMagic, 0xC0, 1}) // P3 drops below 40%
	from.mu.Lock()
	from.tokens = .14 * float64(relayBurstBytes)
	from.mu.Unlock()
	r.forward(a, []byte{envelopeMagic, 0x80, 1}) // P2 drops below 15%
	from.mu.Lock()
	from.tokens = 3
	from.mu.Unlock()
	r.forward(a, []byte{envelopeMagic, 0x40, 1}) // P1 consumes to zero
	<-out.got
	from.mu.Lock()
	from.tokens = 0
	from.mu.Unlock()
	r.forward(a, []byte{envelopeMagic, 0x00, 1}) // P0 uses reserved headroom
	<-out.got
	if r.prioDropped[3].Load() != 1 || r.prioDropped[2].Load() != 1 || r.prioForwarded[1].Load() != 2 || r.prioForwarded[0].Load() != 2 {
		t.Fatalf("forwarded=%d,%d,%d,%d dropped=%d,%d,%d,%d", r.prioForwarded[0].Load(), r.prioForwarded[1].Load(), r.prioForwarded[2].Load(), r.prioForwarded[3].Load(), r.prioDropped[0].Load(), r.prioDropped[1].Load(), r.prioDropped[2].Load(), r.prioDropped[3].Load())
	}
}

func TestRelayControlBurstCannotStarveP1(t *testing.T) {
	now := time.Unix(1000, 0)
	r := newRdptRelay(nil, func() time.Time { return now })
	a, b := mustAddrPort(t, 51011), mustAddrPort(t, 51012)
	out := &relayCaptureConn{got: make(chan []byte, 1)}
	from := &relayEnd{addr: a, tokens: float64(relayBurstBytes), ctrlTokens: relayCtrlBurstBytes, filled: now}
	pair := &relayPair{ends: [2]*relayEnd{from, {addr: b, conn: out}}}
	r.byAddr[a] = pair

	p0 := make([]byte, 1200)
	p0[0] = envelopeMagic
	for i := 0; i < int(relayCtrlBurstBytes)/len(p0)+1; i++ {
		p0[1] = 0 // P0
		r.forward(a, p0)
		select {
		case <-out.got:
		default:
		}
	}
	if from.tokens != float64(relayBurstBytes) {
		t.Fatalf("P0 consumed media tokens: got %v, want %v", from.tokens, float64(relayBurstBytes))
	}
	p1 := []byte{envelopeMagic, 0x40, 1} // P1 keyframe/T0
	r.forward(a, p1)
	select {
	case got := <-out.got:
		if !bytes.Equal(got, p1) {
			t.Fatalf("P1 bytes %x want %x", got, p1)
		}
	default:
		t.Fatal("P1 was starved by a P0 burst")
	}
}

func relayBindPacket(role byte, token [16]byte, nonce uint64, username, password string) []byte {
	p := []byte{relayMagic, relayVersion, relayBind, role}
	p = append(p, token[:]...)
	p = binary.LittleEndian.AppendUint64(p, nonce)
	p = append(p, byte(len(username)))
	p = append(p, username...)
	mac := hmac.New(sha1.New, []byte(password))
	mac.Write(p)
	return mac.Sum(p)
}

// Same bytes as tests/rdpt_tests.cpp and apps/android RdptRelayTest.
func TestRelayBindVector(t *testing.T) {
	var token [16]byte
	for i := range token {
		token[i] = byte(i)
	}
	got := hex.EncodeToString(relayBindPacket(relayRoleClient, token, 0x0102030405060708, "1700000000:room123:client", "c2VjcmV0cGFzc3dvcmQ="))
	want := "a5010102000102030405060708090a0b0c0d0e0f080706050403020119313730303030303030303a726f6f6d3132333a636c69656e74badb6422446b50bd186f74a81f6092ccfca12ba9"
	if got != want {
		t.Fatalf("bind vector\n got %s\nwant %s", got, want)
	}
}

type fakeCreds struct {
	mu      sync.Mutex
	expired map[string]bool
}

func (f *fakeCreds) check(username string, _ time.Time) (string, string, byte, bool, bool) {
	fields := strings.Split(username, ":")
	if len(fields) != 3 || fields[0] == "bad" {
		return "", "", 0, false, false
	}
	role := byte(relayRoleClient)
	if fields[2] == "host" {
		role = relayRoleHost
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	return "pw-" + username, fields[1], role, f.expired[username], true
}

type relayClient struct {
	t    *testing.T
	conn *net.UDPConn
}

func newRelayClient(t *testing.T) *relayClient {
	c, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { c.Close() })
	return &relayClient{t: t, conn: c}
}
func (c *relayClient) send(to net.Addr, p []byte) {
	if _, err := c.conn.WriteTo(p, to); err != nil {
		c.t.Fatal(err)
	}
}
func (c *relayClient) recv(timeout time.Duration) []byte {
	buf := make([]byte, 2048)
	c.conn.SetReadDeadline(time.Now().Add(timeout))
	n, _, err := c.conn.ReadFrom(buf)
	if err != nil {
		return nil
	}
	return buf[:n]
}

func TestRelayPairsAndForwards(t *testing.T) {
	server, err := net.ListenPacket("udp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer server.Close()
	creds := &fakeCreds{expired: map[string]bool{}}
	relay := newRdptRelay(creds.check, time.Now)
	demux := &relayDemux{PacketConn: server, relay: relay}
	// What TURN would read: only non-RDPT datagrams come out of the demux.
	passed := make(chan []byte, 8)
	go func() {
		buf := make([]byte, 2048)
		for {
			n, _, err := demux.ReadFrom(buf)
			if err != nil {
				return
			}
			passed <- append([]byte(nil), buf[:n]...)
		}
	}()
	addr := server.LocalAddr()
	host, client, stranger := newRelayClient(t), newRelayClient(t), newRelayClient(t)
	var token [16]byte
	copy(token[:], "pair-token-0001!")
	hostUser, clientUser := "100:roomA:host", "100:roomA:client"

	host.send(addr, relayBindPacket(relayRoleHost, token, 1, hostUser, "pw-"+hostUser))
	reply := host.recv(time.Second)
	if len(reply) != 21 || reply[2] != relayBound || reply[20] != 0 {
		t.Fatalf("host bound reply %x", reply)
	}
	// Envelopes before the other end exists are dropped.
	host.send(addr, []byte{envelopeMagic, 1, 2, 3})
	client.send(addr, relayBindPacket(relayRoleClient, token, 1, clientUser, "pw-"+clientUser))
	reply = client.recv(time.Second)
	if len(reply) != 21 || reply[2] != relayBound || reply[20] != 1 {
		t.Fatalf("client bound reply %x", reply)
	}
	if got := client.recv(100 * time.Millisecond); got != nil {
		t.Fatalf("early envelope was forwarded: %x", got)
	}
	host.send(addr, []byte{envelopeMagic, 1, 9, 9})
	if got := client.recv(time.Second); string(got) != string([]byte{envelopeMagic, 1, 9, 9}) {
		t.Fatalf("host->client forward %x", got)
	}
	client.send(addr, []byte{envelopeMagic, 2, 7})
	if got := host.recv(time.Second); string(got) != string([]byte{envelopeMagic, 2, 7}) {
		t.Fatalf("client->host forward %x", got)
	}
	// A stranger cannot inject: unknown address.
	stranger.send(addr, []byte{envelopeMagic, 1, 6})
	if got := client.recv(100 * time.Millisecond); got != nil {
		t.Fatalf("stranger envelope forwarded %x", got)
	}
	// Wrong password, wrong role, other room: refused.
	stranger.send(addr, relayBindPacket(relayRoleClient, token, 5, clientUser, "wrong"))
	if r := stranger.recv(time.Second); len(r) != 21 || r[2] != relayRefused || r[20] != refuseAuth {
		t.Fatalf("bad mac reply %x", r)
	}
	stranger.send(addr, relayBindPacket(relayRoleHost, token, 5, clientUser, "pw-"+clientUser))
	if r := stranger.recv(time.Second); len(r) != 21 || r[2] != relayRefused {
		t.Fatalf("role mismatch reply %x", r)
	}
	other := "100:roomB:client"
	stranger.send(addr, relayBindPacket(relayRoleClient, token, 5, other, "pw-"+other))
	if r := stranger.recv(time.Second); len(r) != 21 || r[2] != relayRefused || r[20] != refuseMismatch {
		t.Fatalf("room mismatch reply %x", r)
	}
	// A replayed bind from another address does not move the end.
	stranger.send(addr, relayBindPacket(relayRoleClient, token, 1, clientUser, "pw-"+clientUser))
	if r := stranger.recv(150 * time.Millisecond); r != nil {
		t.Fatalf("replayed bind answered %x", r)
	}
	host.send(addr, []byte{envelopeMagic, 1, 1})
	if got := client.recv(time.Second); len(got) != 3 {
		t.Fatalf("replay moved the client end")
	}
	// NAT rebinding: a newer bind from a new address moves the end (the same credentials prove it).
	moved := newRelayClient(t)
	moved.send(addr, relayBindPacket(relayRoleClient, token, 2, clientUser, "pw-"+clientUser))
	if r := moved.recv(time.Second); len(r) != 21 || r[2] != relayBound {
		t.Fatalf("rebind reply %x", r)
	}
	host.send(addr, []byte{envelopeMagic, 1, 4})
	if got := moved.recv(time.Second); len(got) != 3 {
		t.Fatalf("forward after rebind")
	}
	// An expired credential refreshes its own slot but cannot open a new pair.
	creds.mu.Lock()
	creds.expired[hostUser] = true
	creds.mu.Unlock()
	host.send(addr, relayBindPacket(relayRoleHost, token, 2, hostUser, "pw-"+hostUser))
	if r := host.recv(time.Second); len(r) != 21 || r[2] != relayBound || r[20] != 1 {
		t.Fatalf("expired refresh reply %x", r)
	}
	var token2 [16]byte
	copy(token2[:], "pair-token-0002!")
	host.send(addr, relayBindPacket(relayRoleHost, token2, 1, hostUser, "pw-"+hostUser))
	if r := host.recv(time.Second); len(r) != 21 || r[2] != relayRefused {
		t.Fatalf("expired new pair reply %x", r)
	}
	// STUN/TURN traffic still reaches TURN.
	stun := []byte{0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}
	stranger.send(addr, stun)
	select {
	case got := <-passed:
		if string(got) != string(stun) {
			t.Fatalf("turn got %x", got)
		}
	case <-time.After(time.Second):
		t.Fatal("STUN datagram did not reach TURN")
	}
	if pairs, forwarded, _, _ := relay.stats(); pairs != 1 || forwarded != 4 {
		t.Fatalf("stats pairs=%d forwarded=%d", pairs, forwarded)
	}
}

func TestRelayLimitsAndExpiry(t *testing.T) {
	now := time.Unix(1000, 0)
	clock := func() time.Time { return now }
	creds := &fakeCreds{expired: map[string]bool{}}
	relay := newRdptRelay(creds.check, clock)
	server, err := net.ListenPacket("udp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer server.Close()
	bind := func(i int, room string, port int) []byte {
		var token [16]byte
		token[0], token[1] = byte(i), byte(i>>8)
		user := "100:" + room + ":host"
		return relay.bind(server, mustAddrPort(t, port), relayBindPacket(relayRoleHost, token, 1, user, "pw-"+user))
	}
	for i := 0; i < relayPairsPerRoom; i++ {
		if r := bind(i, "busy", 2000+i); r[2] != relayBound {
			t.Fatalf("pair %d refused", i)
		}
	}
	if r := bind(99, "busy", 2100); r[2] != relayRefused || r[20] != refuseCapacity {
		t.Fatalf("room limit not enforced: %x", r)
	}
	// Idle ends expire; the room's quota frees up.
	now = now.Add(relayEndIdle + 2*time.Second)
	if r := bind(100, "busy", 2200); r[2] != relayBound {
		t.Fatalf("expired pairs were not swept: %x", r)
	}
	if pairs, _, _, _ := relay.stats(); pairs != 1 {
		t.Fatalf("pairs after sweep %d", pairs)
	}
	// Per-end token bucket: a flood beyond the burst is dropped.
	var token [16]byte
	token[0] = 0xEE
	hostUser, clientUser := "100:flood:host", "100:flood:client"
	sink, err := net.ListenPacket("udp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer sink.Close()
	hostAddr := mustAddrPort(t, 3000)
	relay.bind(server, hostAddr, relayBindPacket(relayRoleHost, token, 1, hostUser, "pw-"+hostUser))
	sinkAddr, _ := relayAddr(sink.LocalAddr())
	relay.bind(server, sinkAddr, relayBindPacket(relayRoleClient, token, 1, clientUser, "pw-"+clientUser))
	packet := make([]byte, 1200)
	packet[0], packet[1] = envelopeMagic, 0xC0
	for i := 0; i < 3000; i++ {
		relay.forward(hostAddr, packet)
	}
	_, forwarded, dropped, _ := relay.stats()
	if forwarded > relayBurstBytes/1200+2 || dropped == 0 {
		t.Fatalf("bucket forwarded=%d dropped=%d", forwarded, dropped)
	}
}

func TestRelayRoomQuotaAllowsReplacingPartialPairAtSameAddress(t *testing.T) {
	creds := &fakeCreds{}
	relay := newRdptRelay(creds.check, time.Now)
	server := newRelayClient(t).conn
	var tokens [relayPairsPerRoom + 1][16]byte
	addresses := make([]netip.AddrPort, relayPairsPerRoom)
	for i := 0; i < relayPairsPerRoom; i++ {
		tokens[i][0] = byte(i + 1)
		addresses[i] = mustAddrPort(t, 4000+i)
		user := "100:quota:host"
		reply := relay.bind(server, addresses[i], relayBindPacket(relayRoleHost, tokens[i], 1, user, "pw-"+user))
		if len(reply) != 21 || reply[2] != relayBound {
			t.Fatalf("initial pair %d was refused: %x", i, reply)
		}
	}
	tokens[relayPairsPerRoom][0] = 99
	user := "100:quota:host"
	reply := relay.bind(server, addresses[0], relayBindPacket(relayRoleHost, tokens[relayPairsPerRoom], 1, user, "pw-"+user))
	if len(reply) != 21 || reply[2] != relayBound {
		t.Fatalf("replacement attempt at quota was refused: %x", reply)
	}
	if got := relay.pairCount.Load(); got != relayPairsPerRoom {
		t.Fatalf("pair count after replacement = %d, want %d", got, relayPairsPerRoom)
	}
}

func mustAddrPort(t *testing.T, port int) netip.AddrPort {
	a, ok := relayAddr(&net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: port})
	if !ok {
		t.Fatal("addr")
	}
	return a
}

func TestRelayCredentialsUseTurnSecret(t *testing.T) {
	hub := &publicHub{config: publicConfig{PublicIP: "203.0.113.10", PublicIPv6: "2001:db8::7", TurnPort: 3478, TurnSecret: strings.Repeat("x", 43)}, rooms: map[string]*publicRoom{"room123": {expires: time.Now().Add(time.Minute)}}}
	user := "1700000000:room123:client"
	now := time.Unix(1699999000, 0)
	password, room, role, expired, ok := hub.relayCredentials(user, now)
	if !ok || password != "Sr06fM+zeFl3jpOrZrPneOjSkck=" || room != "room123" || role != relayRoleClient || expired {
		t.Fatalf("credentials %q %q %d %v %v", password, room, role, expired, ok)
	}
	if _, _, _, expired, ok = hub.relayCredentials(user, time.Unix(1700000100, 0)); !ok || !expired {
		t.Fatalf("expired credential: ok=%v expired=%v", ok, expired)
	}
	if _, _, _, _, ok = hub.relayCredentials("1700000000:nope:client", now); ok {
		t.Fatal("unknown room accepted")
	}
	got := rdptRelayAddresses(hub.config)
	if len(got) != 2 || got[0] != "203.0.113.10:3478" || got[1] != "[2001:db8::7]:3478" {
		t.Fatalf("relay addresses %v", got)
	}
}

type shortRelayWriter struct{ net.PacketConn }

func (shortRelayWriter) WriteTo(data []byte, _ net.Addr) (int, error) {
	return len(data) - 1, nil
}

func TestRelayAccountingAndSlotReuse(t *testing.T) {
	creds := &fakeCreds{}
	r := newRdptRelay(creds.check, time.Now)
	server := newRelayClient(t).conn
	host, client := mustAddrPort(t, 10001), mustAddrPort(t, 10002)
	var token [16]byte
	hostUser, clientUser := "100:roomA:host", "100:roomA:client"
	// Reusing the same NAT mapping for repeated partial attempts must not
	// strand empty pairs and exhaust a room's quota before the 30 s sweep.
	for i := 0; i < 2*relayPairsPerRoom; i++ {
		token[0] = byte(i)
		reply := r.bind(server, host, relayBindPacket(relayRoleHost, token, 1, hostUser, "pw-"+hostUser))
		if len(reply) != 21 || reply[2] != relayBound || r.pairCount.Load() != 1 {
			t.Fatalf("attempt %d: reply=%x pairs=%d", i, reply, r.pairCount.Load())
		}
	}
	packet := []byte{envelopeMagic, 1, 2}
	r.forward(host, packet)
	short := shortRelayWriter{server}
	r.handle(short, client, relayBindPacket(relayRoleClient, token, 1, clientUser, "pw-"+clientUser))
	r.forward(host, packet)
	closed := newRelayClient(t).conn
	if err := closed.Close(); err != nil {
		t.Fatal(err)
	}
	moved := mustAddrPort(t, 10003)
	r.handle(closed, moved, relayBindPacket(relayRoleClient, token, 2, clientUser, "pw-"+clientUser))
	r.forward(host, packet)
	if r.forwarded.Load() != 0 || r.dropped.Load() != 3 || r.unpairedDropped.Load() != 1 ||
		r.writeFailed.Load() != 2 || r.bindWriteFailed.Load() != 2 || r.rebindings.Load() != 1 || r.bucketDropped.Load() != 0 {
		t.Fatalf("forwarded=%d dropped=%d unpaired=%d failed=%d bind_failed=%d rebindings=%d bucket=%d",
			r.forwarded.Load(), r.dropped.Load(), r.unpairedDropped.Load(), r.writeFailed.Load(),
			r.bindWriteFailed.Load(), r.rebindings.Load(), r.bucketDropped.Load())
	}
}

type intermittentRelayWriter struct {
	net.PacketConn
	calls int
}

func (w *intermittentRelayWriter) WriteTo(data []byte, addr net.Addr) (int, error) {
	w.calls++
	if w.calls%5 == 0 {
		return len(data) - 1, nil
	}
	return w.PacketConn.WriteTo(data, addr)
}

func TestRDPTPartialSendsUnderLoad(t *testing.T) {
	p := rdptBoundPair(t)
	writer := &intermittentRelayWriter{PacketConn: p.server}
	name := "100:room:client"
	dest, _ := relayAddr(p.client.LocalAddr())
	reply := p.r.bind(writer, dest, relayBindPacket(relayRoleClient, [16]byte{1}, 2, name, "pw-"+name))
	if len(reply) != 21 || reply[2] != relayBound {
		t.Fatal("bind")
	}
	for i := 1; i <= 10000; i++ {
		binary.LittleEndian.PutUint64(p.packet[2:], uint64(i))
		p.send()
		if i%5 != 0 {
			p.read(t)
		}
	}
	if writer.calls != 10000 || p.r.writeFailed.Load() != 2000 || p.r.dropped.Load() != 2000 || p.r.forwarded.Load() != 8001 || p.r.droppedBytes.Load() != 2000*uint64(len(p.packet)) {
		t.Fatalf("calls=%d failed=%d forwarded=%d drops=%d", writer.calls, p.r.writeFailed.Load(), p.r.forwarded.Load(), p.r.dropped.Load())
	}
}

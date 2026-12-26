package main

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"net"
	"net/netip"
	"runtime"
	"testing"
	"time"
)

// One complete RDPT forwarding round through the shared TURN socket. A
// non-RDPT marker returns control to the benchmark's reader. No credentials
// or externally reachable listeners are needed.
func BenchmarkRelayDemux(b *testing.B) {
	open := func() *net.UDPConn {
		conn, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
		if err != nil {
			b.Fatal(err)
		}
		b.Cleanup(func() { conn.Close() })
		if err := conn.SetDeadline(time.Now().Add(30 * time.Second)); err != nil {
			b.Fatal(err)
		}
		return conn
	}
	server, host, client := open(), open(), open()
	creds := &fakeCreds{}
	clock := time.Now()
	r := newRdptRelay(creds.check, func() time.Time { return clock })
	demux := &relayDemux{PacketConn: server, relay: r}
	var token [16]byte
	for i, end := range []*net.UDPConn{host, client} {
		user := []string{"100:room:host", "100:room:client"}[i]
		addr, _ := relayAddr(end.LocalAddr())
		reply := r.bind(server, addr, relayBindPacket(byte(i+1), token, 1, user, "pw-"+user))
		if len(reply) != 21 || reply[2] != relayBound {
			b.Fatalf("bind failed: %x", reply)
		}
	}
	dst := server.LocalAddr().(*net.UDPAddr).AddrPort()
	data := make([]byte, 1150)
	data[0], data[1] = envelopeMagic, 1<<6|1 // media, not the smaller control bucket
	control := []byte{0, 1}
	buf := make([]byte, 2048)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		clock = clock.Add(time.Millisecond)
		if _, err := host.WriteToUDPAddrPort(data, dst); err != nil {
			b.Fatal(err)
		}
		if _, err := host.WriteToUDPAddrPort(control, dst); err != nil {
			b.Fatal(err)
		}
		if n, _, err := demux.ReadFrom(buf); err != nil || n != len(control) {
			b.Fatalf("demux: n=%d err=%v", n, err)
		}
		if n, _, err := client.ReadFromUDPAddrPort(buf); err != nil || n != len(data) || buf[0] != envelopeMagic {
			b.Fatalf("forward: n=%d err=%v", n, err)
		}
	}
}

// BIND and the TURN marker belong to setup and BenchmarkRelayDemux, respectively.
// Keep the UDP fast path (including the kernel write) measurable on its own.
type rdptBenchPair struct {
	r                    *rdptRelay
	server, host, client *net.UDPConn
	src                  netip.AddrPort
	packet               []byte
	buf                  [1232]byte
	clock                time.Time
}

func rdptSocket(tb testing.TB) *net.UDPConn {
	tb.Helper()
	c, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		tb.Fatal(err)
	}
	tb.Cleanup(func() { c.Close() })
	if err = c.SetDeadline(time.Now().Add(2 * time.Minute)); err != nil {
		tb.Fatal(err)
	}
	return c
}

func rdptBoundPair(tb testing.TB) *rdptBenchPair {
	tb.Helper()
	p := &rdptBenchPair{server: rdptSocket(tb), host: rdptSocket(tb), client: rdptSocket(tb), clock: time.Now(), packet: make([]byte, 1150)}
	p.packet[0], p.packet[1] = envelopeMagic, 1<<6|1
	p.src = p.host.LocalAddr().(*net.UDPAddr).AddrPort()
	p.r = newRdptRelay((&fakeCreds{}).check, func() time.Time { return p.clock })
	for i, c := range []*net.UDPConn{p.host, p.client} {
		name := []string{"100:room:host", "100:room:client"}[i]
		reply := p.r.bind(p.server, c.LocalAddr().(*net.UDPAddr).AddrPort(), relayBindPacket(byte(i+1), [16]byte{1}, 1, name, "pw-"+name))
		if len(reply) != 21 || reply[2] != relayBound {
			tb.Fatalf("bind role %d: %x", i+1, reply)
		}
	}
	// Warm up the first stats interval, resolver and UDP writer.
	p.send()
	p.read(tb)
	return p
}
func (p *rdptBenchPair) send() {
	p.clock = p.clock.Add(200 * time.Microsecond) // 46 Mbit/s, below the per-direction media limit
	p.r.forward(p.src, p.packet)
}
func (p *rdptBenchPair) read(tb testing.TB) {
	buf := p.buf[:]
	n, _, err := p.client.ReadFromUDPAddrPort(buf[:])
	if err != nil || !bytes.Equal(buf[:n], p.packet) {
		tb.Fatalf("forward n=%d err=%v", n, err)
	}
}
func (p *rdptBenchPair) verify(tb testing.TB, n int) {
	_, forwarded, dropped, _ := p.r.stats()
	if forwarded != uint64(n+1) || dropped != 0 || p.r.forwardedBytes.Load() != forwarded*uint64(len(p.packet)) {
		tb.Fatalf("forwarded=%d expected=%d dropped=%d", forwarded, n+1, dropped)
	}
}
func TestRDPTForwardZeroAlloc(t *testing.T) {
	p := rdptBoundPair(t)
	// Drain between writes so OS receive buffers cannot hide a failed route.
	alloc := testing.AllocsPerRun(2048, func() { p.send(); p.read(t) })
	p.verify(t, 2049) // AllocsPerRun includes a warmup.
	if alloc != 0 {
		t.Fatalf("UDP forwarding allocated %.3f objects/packet", alloc)
	}
}
func BenchmarkRDPTForward(b *testing.B) {
	p := rdptBoundPair(b)
	b.ReportAllocs()
	b.SetBytes(int64(len(p.packet)))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		p.send()
	}
	b.StopTimer()
	p.verify(b, b.N)
	p.read(b)
}

// Compare scalar and batch receive + forwarding on the same stream. Both
// consume a boundary marker every 32 packets without converting it to a Pion
// net.Addr. Setup, client writes and verification reads are outside the timer.
func BenchmarkRDPTForwardBatch(b *testing.B) {
	modes := []string{"0"}
	if runtime.GOOS == "linux" {
		modes = append(modes, "1")
	}
	for _, enabled := range modes {
		b.Run("enabled="+enabled, func(b *testing.B) {
			b.Setenv("RDPPLUS_RELAY_BATCH_ENABLED", enabled)
			p := rdptBoundPair(b)
			dst := p.server.LocalAddr().(*net.UDPAddr).AddrPort()
			var buf [1232]byte
			demux := &relayDemux{PacketConn: p.server, relay: p.r}
			marker := []byte{0x40, 0, 0, 0}
			var batch *relayBatchReader
			if enabled == "1" && runtime.GOOS == "linux" {
				batch = newRelayBatchReader(p.server, 32)
				if batch == nil {
					b.Fatal("batch reader unavailable")
				}
			}
			b.ReportAllocs()
			b.SetBytes(int64(len(p.packet)))
			b.ResetTimer()
			b.StopTimer()
			for i := 0; i < b.N; {
				count := min(32, b.N-i)
				for j := 0; j < count; j++ {
					binary.LittleEndian.PutUint64(p.packet[2:], uint64(i+j+1))
					if _, err := p.host.WriteToUDPAddrPort(p.packet, dst); err != nil {
						b.Fatal(err)
					}
				}
				if _, err := p.host.WriteToUDPAddrPort(marker, dst); err != nil {
					b.Fatal(err)
				}
				p.clock = p.clock.Add(time.Duration(count) * 200 * time.Microsecond)
				b.StartTimer()
				if batch != nil {
					n, addr, valid, err := batch.readDemux(demux, buf[:])
					if err != nil || !valid || addr != p.src || !bytes.Equal(buf[:n], marker) {
						b.Fatalf("batch boundary n=%d err=%v", n, err)
					}
				} else {
					for j := 0; j <= count; j++ {
						n, addr, err := p.server.ReadFromUDPAddrPort(buf[:])
						if err != nil || addr != p.src {
							b.Fatalf("scalar read n=%d err=%v", n, err)
						}
						if p.r.handle(p.server, addr, buf[:n]) != (j < count) || (j == count && !bytes.Equal(buf[:n], marker)) {
							b.Fatal("scalar boundary")
						}
					}
				}
				b.StopTimer()
				for j := 0; j < count; j++ {
					binary.LittleEndian.PutUint64(p.packet[2:], uint64(i+j+1))
					p.read(b)
				}
				i += count
			}
			p.verify(b, b.N)
		})
	}
}

func TestRDPTRegisteredHosts(t *testing.T) {
	for _, n := range []int{32, 64, 128, 256} {
		t.Run(fmt.Sprint(n), func(t *testing.T) {
			t.Setenv("RDPPLUS_MAX_ROOMS", "256")
			hub := &publicHub{config: publicConfig{EnrollmentToken: secret()}, rooms: map[string]*publicRoom{}}
			runtime.GC()
			var before, after runtime.MemStats
			runtime.ReadMemStats(&before)
			start := time.Now()
			for i := 0; i < n; i++ {
				out := diagRequest(t, hub, "POST", "/v1/register", hub.config.EnrollmentToken, map[string]string{"clientToken": clientCapability(secret())})
				if out.Code != 201 {
					t.Fatalf("registration %d/%d: %d", i+1, n, out.Code)
				}
			}
			elapsed := time.Since(start)
			runtime.ReadMemStats(&after)
			if len(hub.rooms) != n {
				t.Fatalf("rooms=%d want=%d", len(hub.rooms), n)
			}
			t.Logf("hosts=%d registration_us=%d allocated_bytes=%d gc_pause_ns=%d", n, elapsed.Microseconds(), after.TotalAlloc-before.TotalAlloc, after.PauseTotalNs-before.PauseTotalNs)
		})
	}
}

package main

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"net"
	"sync"
	"testing"
	"time"
)

func TestRDPTRouteReplacementAndRevocation(t *testing.T) {
	p := rdptBoundPair(t)
	old := p.client
	next := rdptSocket(t)
	oldAddr, _ := relayAddr(p.client.LocalAddr())
	nextAddr, _ := relayAddr(next.LocalAddr())
	name := "100:room:client"
	bind := func(c *net.UDPConn, nonce uint64) {
		addr, _ := relayAddr(c.LocalAddr())
		reply := p.r.bind(p.server, addr, relayBindPacket(relayRoleClient, [16]byte{1}, nonce, name, "pw-"+name))
		if len(reply) != 21 || reply[2] != relayBound {
			t.Fatalf("rebind %d rejected", nonce)
		}
	}
	bind(next, 2)
	if p.r.routeFor(oldAddr) != nil {
		t.Fatal("previous address still authorized")
	}
	p.send()
	p.client = next
	p.read(t)
	var wg sync.WaitGroup
	stop := make(chan struct{})
	var once sync.Once
	finish := func() { once.Do(func() { close(stop); wg.Wait() }) }
	defer finish()
	start := p.r.forwarded.Load()
	for i := 0; i < 4; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for {
				select {
				case <-stop:
					return
				default:
					p.r.forward(p.src, p.packet)
				}
			}
		}()
	}
	deadline := time.Now().Add(2 * time.Second)
	for p.r.forwarded.Load() < start+100 && time.Now().Before(deadline) {
		time.Sleep(time.Microsecond)
	}
	if p.r.forwarded.Load() < start+100 {
		t.Fatal("no active traffic")
	}
	for i := uint64(3); i <= 130; i++ {
		if i%2 == 0 {
			bind(next, i)
		} else {
			bind(old, i)
		}
	}
	p.r.revokeRoom("room")
	finish()
	if p.r.routeFor(p.src) != nil || p.r.routeFor(nextAddr) != nil || p.r.routeFor(oldAddr) != nil {
		t.Fatal("route survived revokeRoom")
	}
	// In-flight writes may finish. No packet begun after revocation may be forwarded.
	dropped := p.r.unpairedDropped.Load()
	forwarded := p.r.forwarded.Load()
	for i := 0; i < 4096; i++ {
		p.r.forward(p.src, p.packet)
	}
	if p.r.unpairedDropped.Load() != dropped+4096 || p.r.forwarded.Load() != forwarded {
		t.Fatal("revoked route accepted new packets")
	}
	if pairs, _, _, _ := p.r.stats(); pairs != 0 {
		t.Fatal("revocation leaked a pair")
	}
}

// Multiple clients share one UDP listener. Each source interleaves media with
// TURN ChannelData. A per-round barrier bounds OS buffers without pacing reads.
func TestRDPTMixedTraffic(t *testing.T) {
	for _, enabled := range []string{"0", "1"} {
		t.Run("batch="+enabled, func(t *testing.T) {
			t.Setenv("RDPPLUS_RELAY_BATCH_ENABLED", enabled)
			const peers, rounds, burst = 8, 256, 8
			server := rdptSocket(t)
			dst := server.LocalAddr().(*net.UDPAddr).AddrPort()
			if err := server.SetReadBuffer(4 << 20); err != nil {
				t.Fatal(err)
			}
			clock := time.Now()
			r := newRdptRelay((&fakeCreds{}).check, func() time.Time { return clock })
			demux := &relayDemux{PacketConn: server, relay: r}
			var hosts, clients [peers]*net.UDPConn
			for i := 0; i < peers; i++ {
				hosts[i], clients[i] = rdptSocket(t), rdptSocket(t)
				for j, c := range []*net.UDPConn{hosts[i], clients[i]} {
					user := fmt.Sprintf("100:r%d:%s", i, []string{"host", "client"}[j])
					src, _ := relayAddr(c.LocalAddr())
					reply := r.bind(server, src, relayBindPacket(byte(j+1), [16]byte{byte(i + 1)}, 1, user, "pw-"+user))
					if len(reply) != 21 || reply[2] != relayBound {
						t.Fatalf("bind %d role %d", i, j)
					}
				}
			}
			var buf [2048]byte
			start := time.Now()
			for round := 0; round < rounds; round++ {
				clock = clock.Add(2 * time.Millisecond)
				sent := make(chan error, peers)
				for i, c := range hosts {
					go func() {
						var p [1150]byte
						p[0], p[1], p[10] = envelopeMagic, 0x41, byte(i)
						for j := 0; j < burst; j++ {
							binary.LittleEndian.PutUint64(p[2:], uint64(round*burst+j))
							if _, err := c.WriteToUDPAddrPort(p[:], dst); err != nil {
								sent <- err
								return
							}
						}
						_, err := c.WriteToUDPAddrPort([]byte{0x40, byte(i), 0, 4, 1, 2, 3, byte(round)}, dst)
						sent <- err
					}()
				}
				for range hosts {
					if err := <-sent; err != nil {
						t.Fatal(err)
					}
				}
				if err := server.SetReadDeadline(time.Now().Add(2 * time.Second)); err != nil {
					t.Fatal(err)
				}
				var seen [peers]bool
				for range hosts {
					n, src, err := demux.ReadFrom(buf[:])
					i := int(buf[1])
					if err != nil || n != 8 || i >= peers || seen[i] || !bytes.Equal(buf[:n], []byte{0x40, byte(i), 0, 4, 1, 2, 3, byte(round)}) || src.String() != hosts[i].LocalAddr().String() {
						t.Fatalf("TURN corruption round=%d n=%d err=%v", round, n, err)
					}
					seen[i] = true
				}
				for i, c := range clients {
					if err := c.SetReadDeadline(time.Now().Add(2 * time.Second)); err != nil {
						t.Fatal(err)
					}
					for j := 0; j < burst; j++ {
						n, from, err := c.ReadFromUDPAddrPort(buf[:])
						if err != nil || n != 1150 || from != dst || buf[0] != envelopeMagic || int(buf[10]) != i || binary.LittleEndian.Uint64(buf[2:]) != uint64(round*burst+j) {
							t.Fatalf("cross-route, lost or reordered media room=%d round=%d j=%d err=%v", i, round, j, err)
						}
					}
				}
			}
			if pairs, fwd, drops, _ := r.stats(); pairs != peers || fwd != peers*rounds*burst || drops != 0 {
				t.Fatalf("pairs=%d forwarded=%d drops=%d", pairs, fwd, drops)
			}
			t.Logf("batch=%s rdpt=%d turn=%d pps=%.0f", enabled, peers*rounds*burst, peers*rounds, float64(peers*rounds*(burst+1))/time.Since(start).Seconds())
		})
	}
}

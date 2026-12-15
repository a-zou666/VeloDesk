package main

import (
	"net"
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
	data[0] = envelopeMagic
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

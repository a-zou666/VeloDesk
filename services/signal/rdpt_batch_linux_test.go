//go:build linux

package main

import (
	"bytes"
	"errors"
	"net"
	"syscall"
	"testing"
	"time"
)

func TestRDPTLinuxUnsupportedBatchFallback(t *testing.T) {
	for _, errno := range []syscall.Errno{syscall.ENOSYS, syscall.EOPNOTSUPP} {
		for _, op := range []string{"receive", "send"} {
			t.Run(op+"-"+errno.Error(), func(t *testing.T) {
				p := rdptBoundPair(t)
				batch := newRelayBatchReader(p.server, 8)
				if batch == nil {
					t.Fatal("batch reader unavailable")
				}
				v := &batch.rx
				if op == "send" {
					v = &batch.tx
				}
				calls := 0
				v.call = func(uintptr) bool { calls++; v.err = errno; v.n = 0; return true }
				d := &relayDemux{PacketConn: p.server, relay: p.r, batch: batch}
				dst, _ := relayAddr(p.server.LocalAddr())
				marker := []byte{0x40, 1, 0, 0}
				for _, c := range []*net.UDPConn{p.server, p.client} {
					if err := c.SetReadDeadline(time.Now().Add(2 * time.Second)); err != nil {
						t.Fatal(err)
					}
				}
				for i := 0; i < 2; i++ {
					for _, packet := range [][]byte{p.packet, marker} {
						if _, err := p.host.WriteToUDPAddrPort(packet, dst); err != nil {
							t.Fatal(err)
						}
					}
					var buf [2048]byte
					n, addr, err := d.ReadFrom(buf[:])
					if err != nil || !bytes.Equal(buf[:n], marker) || addr.String() != p.host.LocalAddr().String() {
						t.Fatal("TURN read loop lost a datagram during fallback")
					}
					p.read(t)
				}
				if calls != 1 || d.batch != nil {
					t.Fatal("unsupported syscall retried")
				}
				p.verify(t, 2)
			})
		}
	}
}

func TestRDPTLinuxBatchTailAndShutdown(t *testing.T) {
	t.Setenv("RDPPLUS_RELAY_BATCH_ENABLED", "1")
	t.Setenv("RDPPLUS_RELAY_BATCH", "32")
	p := rdptBoundPair(t)
	demux := &relayDemux{PacketConn: p.server, relay: p.r}
	dst, _ := relayAddr(p.server.LocalAddr())
	// Leave one message in the second recvmmsg() call. No further packets
	// are sent to unblock the reader if it waits for a full 32-packet batch.
	for i := 0; i < 33; i++ {
		marker := []byte{0x40, 1, 0, 4, 0, 0, 0, byte(i)}
		if _, err := p.host.WriteToUDPAddrPort(marker, dst); err != nil {
			t.Fatal(err)
		}
	}
	if err := p.server.SetReadDeadline(time.Now().Add(time.Second)); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 33; i++ {
		var buf [2048]byte
		n, src, err := demux.ReadFrom(buf[:])
		if err != nil || n != 8 || src.String() != p.host.LocalAddr().String() || !bytes.Equal(buf[:n], []byte{0x40, 1, 0, 4, 0, 0, 0, byte(i)}) {
			t.Fatalf("datagram %d n=%d err=%v", i, n, err)
		}
	}
	if demux.batch == nil {
		t.Fatal("batch enabled but scalar path used")
	}
	closed := make(chan error, 1)
	go func() { var b [2048]byte; _, _, err := demux.ReadFrom(b[:]); closed <- err }()
	if err := p.server.Close(); err != nil {
		t.Fatal(err)
	}
	select {
	case err := <-closed:
		if !errors.Is(err, net.ErrClosed) {
			t.Fatalf("shutdown: %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("blocked batch reader after shutdown")
	}
	p.send()
	if p.r.writeFailed.Load() != 1 || p.r.forwarded.Load() != 1 {
		t.Fatal("closed batch send counted as successful")
	}
}

// On Linux an oversized second datagram forces sendmmsg to return a
// successful prefix of one. Account failures without replaying that prefix.
func TestRDPTLinuxPartialBatch(t *testing.T) {
	p := rdptBoundPair(t)
	batch := newRelayBatchReader(p.server, 32)
	if batch == nil {
		t.Fatal("batch reader unavailable")
	}
	items := []relayForwardSend{
		{dest: p.src, packet: p.packet},
		{dest: p.src, packet: append([]byte{envelopeMagic, 0x41}, make([]byte, 65534)...)},
		{dest: p.src, packet: []byte{envelopeMagic, 0x41, 7}},
	}
	p.r.forwardBatch(items, batch)
	p.read(t)
	_, sent, drops, _ := p.r.stats()
	if sent+drops != 4 || sent < 2 || drops < 1 || drops != p.r.writeFailed.Load() {
		t.Fatalf("partial batch accounting sent=%d dropped=%d failed=%d", sent, drops, p.r.writeFailed.Load())
	}
	if sent == 3 {
		p.packet = items[2].packet
		p.read(t)
	}
	if p.r.forwardedBytes.Load()+p.r.droppedBytes.Load() != uint64(1150*2+65536+3) {
		t.Fatal("partial batch byte accounting")
	}
	if err := p.client.SetReadDeadline(time.Now().Add(100 * time.Millisecond)); err != nil {
		t.Fatal(err)
	}
	var buf [1232]byte
	if n, _, err := p.client.ReadFromUDPAddrPort(buf[:]); err == nil {
		t.Fatalf("duplicated successful prefix, n=%d", n)
	} else if timeout, ok := err.(net.Error); !ok || !timeout.Timeout() {
		t.Fatal(err)
	}
}

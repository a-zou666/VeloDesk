package main

import (
	"net"
	"testing"
	"time"
)

func TestBurstBoundariesAndRepeat(t *testing.T) {
	start := time.Unix(100, 0)
	p := burstPolicy{started: start, after: 20 * time.Second, duration: 30 * time.Second, period: 1200 * time.Second}
	for _, row := range []struct {
		second int
		active bool
	}{{19, false}, {20, true}, {49, true}, {50, false}, {1219, false}, {1220, true}, {1250, false}} {
		if p.active(start.Add(time.Duration(row.second)*time.Second)) != row.active {
			t.Fatal(row)
		}
	}
}
func TestLossCountersTrackActiveTCPAllocations(t *testing.T) {
	p := &burstPolicy{started: time.Now(), duration: time.Hour, loss: 1}
	c := &lossyConn{burst: p, tcp: true}
	n, err := c.WriteTo([]byte{1, 2, 3}, &net.UDPAddr{})
	if err != nil || n != 3 || p.packets.Load() != 1 || p.dropped.Load() != 1 || p.tcpPackets.Load() != 1 || p.tcpDropped.Load() != 1 {
		t.Fatal(n, err)
	}
	c.tcp = false
	c.WriteTo([]byte{1}, &net.UDPAddr{})
	if p.packets.Load() != 2 || p.dropped.Load() != 2 || p.tcpPackets.Load() != 1 || p.tcpDropped.Load() != 1 {
		t.Fatal("UDP counts polluted TCP evidence")
	}
}

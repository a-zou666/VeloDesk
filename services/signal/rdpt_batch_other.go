//go:build !linux

package main

import (
	"errors"
	"net"
	"net/netip"
)

// Non-Linux platforms use the scalar UDP reader and writer.
type relayBatchReader struct{}

func newRelayBatchReader(_ *net.UDPConn, _ int) *relayBatchReader { return nil }

func (r *relayBatchReader) readDemux(_ *relayDemux, _ []byte) (int, netip.AddrPort, bool, error) {
	return 0, netip.AddrPort{}, false, errors.New("relay batching unavailable")
}

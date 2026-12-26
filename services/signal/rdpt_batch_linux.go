//go:build linux

package main

import (
	"errors"
	"io"
	"log"
	"net"
	"net/netip"
	"runtime"
	"syscall"
	"unsafe"

	"golang.org/x/sys/unix"
)

type relayMmsghdr struct {
	hdr unix.Msghdr
	len uint32
}

// recvmmsg and sendmmsg require a contiguous array of mmsghdr. Their
// pointers, lengths and address storage must never alias across directions.
type relayMessageVector struct {
	msgs  []relayMmsghdr
	names []unix.RawSockaddrAny
	iovs  []unix.Iovec

	op, flags  uintptr
	start, end int
	n          int
	err        error
	call       func(uintptr) bool
}

func (v *relayMessageVector) init(batch int, op, flags uintptr) {
	v.msgs = make([]relayMmsghdr, batch)
	v.names = make([]unix.RawSockaddrAny, batch)
	v.iovs = make([]unix.Iovec, batch)
	v.op, v.flags = op, flags
	// Bind the method once. RawConn takes a callback through an interface.
	v.call = v.invoke
	for i := range v.msgs {
		h := &v.msgs[i].hdr
		h.Name = (*byte)(unsafe.Pointer(&v.names[i]))
		h.Iov = &v.iovs[i]
		h.Iovlen = 1
	}
}

func (v *relayMessageVector) invoke(fd uintptr) bool {
	for {
		n, _, errno := unix.RawSyscall6(v.op, fd, uintptr(unsafe.Pointer(&v.msgs[v.start])),
			uintptr(v.end-v.start), v.flags, 0, 0)
		runtime.KeepAlive(v)
		switch errno {
		case syscall.EINTR:
			continue
		case syscall.EAGAIN: // EWOULDBLOCK on Linux
			if v.op == unix.SYS_RECVMMSG {
				// Reads may wait in netpoll. A sendmmsg flush is deliberately
				// non-blocking because it runs in the shared TURN reader.
				return false
			}
			v.n, v.err = 0, errno
			return true
		case 0:
			v.n, v.err = int(n), nil
			if n == 0 {
				v.err = io.ErrNoProgress
			}
		default:
			v.n, v.err = 0, errno
		}
		return true
	}
}

type relayBatchReader struct {
	conn          *net.UDPConn
	raw           syscall.RawConn
	rx, tx        relayMessageVector
	bufs          [][relayMaxDatagram]byte
	current       int
	scalar        bool
	inputs, sends []relayForwardSend
}

func (r *relayBatchReader) fallback(op string, err error) bool {
	if !errors.Is(err, syscall.ENOSYS) && !errors.Is(err, syscall.EOPNOTSUPP) {
		return false
	}
	log.Printf("RDPT_RELAY %s unsupported (%v), using scalar UDP I/O", op, err)
	r.scalar = true
	return true
}

func newRelayBatchReader(conn *net.UDPConn, batch int) *relayBatchReader {
	if conn == nil || batch <= 1 || batch > maxRelayBatch {
		return nil
	}
	raw, err := conn.SyscallConn()
	if err != nil {
		return nil
	}
	r := &relayBatchReader{
		conn: conn, raw: raw,
		bufs:   make([][relayMaxDatagram]byte, batch),
		inputs: make([]relayForwardSend, batch),
		sends:  make([]relayForwardSend, batch),
	}
	r.rx.init(batch, unix.SYS_RECVMMSG, unix.MSG_DONTWAIT|unix.MSG_TRUNC)
	r.tx.init(batch, unix.SYS_SENDMMSG, unix.MSG_DONTWAIT)
	for i := range r.bufs {
		r.rx.iovs[i].Base = &r.bufs[i][0]
		r.rx.iovs[i].SetLen(relayMaxDatagram)
	}
	return r
}

func (r *relayBatchReader) refill() error {
	v := &r.rx
	for i := range v.msgs {
		v.msgs[i].len = 0
		v.msgs[i].hdr.Flags = 0
		v.msgs[i].hdr.Namelen = uint32(unsafe.Sizeof(v.names[i]))
	}
	v.start, v.end = 0, len(v.msgs)
	if err := r.raw.Read(v.call); err != nil {
		return err
	}
	r.current = 0
	return v.err
}

func (r *relayBatchReader) readDemux(d *relayDemux, p []byte) (int, netip.AddrPort, bool, error) {
	for {
		if r.current >= r.rx.n {
			// Drain every datagram already returned by recvmmsg before
			// retiring the batch reader after a sendmmsg failure.
			if r.scalar {
				return 0, netip.AddrPort{}, false, nil
			}
			if err := r.refill(); err != nil {
				if r.fallback("recvmmsg", err) {
					return 0, netip.AddrPort{}, false, nil
				}
				return 0, netip.AddrPort{}, false, err
			}
		}
		count := 0
		for r.current < r.rx.n {
			i := r.current
			r.current++
			msg := &r.rx.msgs[i]
			if msg.hdr.Flags&unix.MSG_TRUNC != 0 || msg.len > relayMaxDatagram {
				d.relay.dropTruncated(uint64(msg.len))
				continue
			}
			addr, ok := relayRawAddr(&r.rx.names[i])
			if !ok {
				continue
			}
			packet := r.bufs[i][:msg.len]
			if len(packet) > 0 && packet[0] == envelopeMagic {
				r.inputs[count] = relayForwardSend{dest: addr, packet: packet}
				count++
				continue
			}
			// A bind can change the destination. Flush earlier media before
			// processing it or returning the next TURN datagram to Pion.
			d.relay.forwardBatch(r.inputs[:count], r)
			count = 0
			if len(packet) > 0 && packet[0] == relayMagic {
				d.relay.handle(d.PacketConn, addr, packet)
				continue
			}
			if len(packet) <= len(p) {
				return copy(p, packet), addr, true, nil
			}
		}
		d.relay.forwardBatch(r.inputs[:count], r)
	}
}

// Only packets for the reader's socket use its raw descriptor. Other bound
// sockets (e.g. IPv6) use their own UDP writer, in the original packet order.
func (r *rdptRelay) forwardBatch(inputs []relayForwardSend, sender *relayBatchReader) {
	count := 0
	for _, input := range inputs {
		item := &sender.sends[count]
		if !r.prepareForward(input.dest, input.packet, item) {
			continue
		}
		if item.udpConn != sender.conn {
			sender.sendForwards(r, sender.sends[:count])
			count = 0
			r.sendForward(*item)
			continue
		}
		count++
		if count == len(sender.sends) {
			sender.sendForwards(r, sender.sends[:count])
			count = 0
		}
	}
	sender.sendForwards(r, sender.sends[:count])
}

func (r *relayBatchReader) sendForwards(relay *rdptRelay, items []relayForwardSend) {
	if r.scalar {
		for _, item := range items {
			relay.sendForward(item)
		}
		return
	}
	v := &r.tx
	for i, item := range items {
		v.iovs[i].Base = &item.packet[0]
		v.iovs[i].SetLen(len(item.packet))
		v.msgs[i].len = 0
		if item.dest.Addr().Is4() {
			name := (*unix.RawSockaddrInet4)(unsafe.Pointer(&v.names[i]))
			*name = unix.RawSockaddrInet4{Family: unix.AF_INET, Port: bitsReverse16(item.dest.Port()), Addr: item.dest.Addr().As4()}
			v.msgs[i].hdr.Namelen = uint32(unsafe.Sizeof(*name))
		} else {
			name := (*unix.RawSockaddrInet6)(unsafe.Pointer(&v.names[i]))
			*name = unix.RawSockaddrInet6{Family: unix.AF_INET6, Port: bitsReverse16(item.dest.Port()), Addr: item.dest.Addr().As16()}
			v.msgs[i].hdr.Namelen = uint32(unsafe.Sizeof(*name))
		}
	}
	v.start, v.end = 0, len(items)
	for v.start < v.end {
		err := r.raw.Write(v.call)
		sendErr := err
		if sendErr == nil {
			sendErr = v.err
		}
		if sendErr != nil && r.fallback("sendmmsg", sendErr) {
			for _, item := range items[v.start:] {
				relay.sendForward(item)
			}
			return
		}
		if err != nil {
			// A deadline or Close applies to the entire unsent suffix.
			for _, item := range items[v.start:] {
				relay.accountForward(item, 0, err)
			}
			return
		}
		if v.err != nil {
			if errors.Is(v.err, syscall.EAGAIN) || errors.Is(v.err, syscall.EWOULDBLOCK) {
				relay.eagain.Add(1)
				for _, item := range items[v.start:] {
					relay.accountForward(item, 0, v.err)
				}
				return
			}
			// A datagram error (e.g. EMSGSIZE) is specific to the first
			// unsent packet. Preserve both the sent prefix and valid tail.
			relay.accountForward(items[v.start], 0, v.err)
			v.start++
			continue
		}
		end := v.start + v.n
		for ; v.start < end; v.start++ {
			relay.accountForward(items[v.start], int(v.msgs[v.start].len), nil)
		}
	}
}

func relayRawAddr(raw *unix.RawSockaddrAny) (netip.AddrPort, bool) {
	switch raw.Addr.Family {
	case unix.AF_INET:
		addr := (*unix.RawSockaddrInet4)(unsafe.Pointer(raw))
		return netip.AddrPortFrom(netip.AddrFrom4(addr.Addr), bitsReverse16(addr.Port)), true
	case unix.AF_INET6:
		addr := (*unix.RawSockaddrInet6)(unsafe.Pointer(raw))
		return netip.AddrPortFrom(netip.AddrFrom16(addr.Addr).Unmap(), bitsReverse16(addr.Port)), true
	default:
		return netip.AddrPort{}, false
	}
}

func bitsReverse16(value uint16) uint16 {
	return value>>8 | value<<8
}

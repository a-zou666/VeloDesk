// Command lossyturn is a local TURN relay for media tests. It adds a fixed
// one-way delay and drops a fraction of relayed packets at random, so the
// host's congestion control can be measured on a path whose loss does not
// come from congestion. Listens on one local address (WebRTC skips loopback).
package main

import (
	"flag"
	"fmt"
	"log"
	"math/rand/v2"
	"net"
	"os"
	"os/signal"
	"sync"
	"sync/atomic"
	"time"

	"github.com/pion/turn/v4"
)

type delayed struct {
	at   time.Time
	data []byte
	to   net.Addr
}

// A repeatable burst on the UDP allocation path. TCP allocations use a separate
// generator as an independent stable test transport, unless tcp-bursts is enabled.
type burstPolicy struct {
	started                 time.Time
	after, duration, period time.Duration
	loss                    float64
	packets, dropped        atomic.Uint64
	tcpPackets, tcpDropped  atomic.Uint64
}

func (p *burstPolicy) active(now time.Time) bool {
	elapsed := now.Sub(p.started) - p.after
	if elapsed < 0 {
		return false
	}
	if p.period > 0 {
		elapsed %= p.period
	}
	return elapsed < p.duration
}

// lossyConn applies loss and delay to packets the relay sends to a peer.
// Every relayed packet crosses exactly one such socket per direction.
// With a rate set, packets also leave at most at that rate; a packet that
// would wait longer than maxQueue is dropped (0 behaves like a policer).
type lossyConn struct {
	net.PacketConn
	loss      float64
	burst     *burstPolicy
	tcp       bool
	bps       float64
	maxQueue  time.Duration
	busyUntil time.Time
	mu        sync.Mutex
	queue     chan delayed
}

func (c *lossyConn) WriteTo(p []byte, addr net.Addr) (int, error) {
	loss := c.loss
	if c.burst != nil {
		c.burst.packets.Add(1)
		if c.tcp {
			c.burst.tcpPackets.Add(1)
		}
		if c.burst.active(time.Now()) {
			loss = c.burst.loss
		}
	}
	if rand.Float64() < loss {
		if c.burst != nil {
			c.burst.dropped.Add(1)
			if c.tcp {
				c.burst.tcpDropped.Add(1)
			}
		}
		return len(p), nil
	}
	now := time.Now()
	at := now
	if c.bps > 0 {
		c.mu.Lock()
		start := c.busyUntil
		if start.Before(now) {
			start = now
		}
		if start.Sub(now) > c.maxQueue {
			c.mu.Unlock()
			return len(p), nil
		}
		c.busyUntil = start.Add(time.Duration(float64(len(p)*8) / c.bps * float64(time.Second)))
		at = c.busyUntil
		c.mu.Unlock()
	}
	c.queue <- delayed{at, append([]byte(nil), p...), addr}
	return len(p), nil
}

func (c *lossyConn) run(delay time.Duration) {
	for d := range c.queue {
		time.Sleep(time.Until(d.at.Add(delay)))
		c.PacketConn.WriteTo(d.data, d.to)
	}
}

func (c *lossyConn) Close() error { close(c.queue); return c.PacketConn.Close() }

type generator struct {
	turn.RelayAddressGeneratorStatic
	loss     float64
	delay    time.Duration
	bps      float64
	maxQueue time.Duration
	burst    *burstPolicy
	tcp      bool
}

func (g *generator) AllocatePacketConn(network string, port int) (net.PacketConn, net.Addr, error) {
	conn, addr, err := g.RelayAddressGeneratorStatic.AllocatePacketConn(network, port)
	if err != nil {
		return nil, nil, err
	}
	lossy := &lossyConn{PacketConn: conn, loss: g.loss, burst: g.burst, tcp: g.tcp, bps: g.bps, maxQueue: g.maxQueue, queue: make(chan delayed, 65536)}
	go lossy.run(g.delay)
	return lossy, addr, nil
}

func main() {
	host := flag.String("host", "127.0.0.1", "local IPv4 address to listen and relay on")
	port := flag.Int("port", 34780, "UDP listen port")
	loss := flag.Float64("loss", 0.06, "fraction of relayed packets dropped per direction")
	delay := flag.Duration("delay", 40*time.Millisecond, "one-way delay added to relayed packets")
	kbps := flag.Float64("kbps", 0, "bottleneck rate per direction in kbit/s; 0 means unlimited")
	maxQueue := flag.Duration("queue", 200*time.Millisecond, "longest wait at the bottleneck before a packet is dropped")
	tcpPort := flag.Int("tcp-port", 0, "optional stable TURN-over-TCP listener port")
	tcpBursts := flag.Bool("tcp-bursts", false, "apply bursts to TCP allocations too, for long-running transport tests")
	after := flag.Duration("burst-after", 10*time.Second, "first burst starts after this interval")
	duration := flag.Duration("burst-duration", 0, "burst length; zero disables bursts")
	period := flag.Duration("burst-period", 0, "repeat interval; zero means one burst")
	burstLoss := flag.Float64("burst-loss", 0.5, "loss fraction during a burst")
	seconds := flag.Duration("stop-after", 0, "optional bounded fixture lifetime")
	ready := flag.String("ready", "", "write local fixture ICE config to this path")
	flag.Parse()
	listener, err := net.ListenPacket("udp4", fmt.Sprintf("%s:%d", *host, *port))
	if err != nil {
		log.Fatal(err)
	}
	const user, pass, realm = "lossy", "lossy-test", "rdpplus"
	key := turn.GenerateAuthKey(user, realm, pass)
	ip := net.ParseIP(*host)
	policy := &burstPolicy{started: time.Now(), after: *after, duration: *duration, period: *period, loss: *burstLoss}
	udpGenerator := &generator{RelayAddressGeneratorStatic: turn.RelayAddressGeneratorStatic{RelayAddress: ip, Address: *host}, loss: *loss, delay: *delay, bps: *kbps * 1000, maxQueue: *maxQueue, burst: policy}
	listeners := []turn.ListenerConfig{}
	if *tcpPort > 0 {
		tcp, err := net.Listen("tcp4", fmt.Sprintf("%s:%d", *host, *tcpPort))
		if err != nil {
			log.Fatal(err)
		}
		tcpGenerator := &generator{RelayAddressGeneratorStatic: turn.RelayAddressGeneratorStatic{RelayAddress: ip, Address: *host}, delay: *delay, tcp: true}
		if *tcpBursts {
			tcpGenerator.burst = policy
		}
		listeners = append(listeners, turn.ListenerConfig{Listener: tcp, RelayAddressGenerator: tcpGenerator})
	}
	server, err := turn.NewServer(turn.ServerConfig{
		Realm: realm,
		AuthHandler: func(username, _ string, _ net.Addr) ([]byte, bool) {
			return key, username == user
		},
		PacketConnConfigs: []turn.PacketConnConfig{{
			PacketConn:            listener,
			RelayAddressGenerator: udpGenerator,
		}},
		ListenerConfigs: listeners,
	})
	if err != nil {
		log.Fatal(err)
	}
	// Same layout as tmp ice.conf files read by rdpplus-host --relay-self-test.
	second := fmt.Sprintf("turn:%s:%d?transport=udp", *host, *port)
	if *tcpPort > 0 {
		second = fmt.Sprintf("turn:%s:%d?transport=tcp", *host, *tcpPort)
	}
	ice := fmt.Sprintf("rdpplus-ice-v1\nturn:%s:%d?transport=udp\n%s\n%s\n%s\nrelay\n", *host, *port, second, user, pass)
	fmt.Print(ice)
	if *ready != "" {
		if err := os.WriteFile(*ready, []byte(ice), 0600); err != nil {
			log.Fatal(err)
		}
	}
	stop := make(chan os.Signal, 1)
	signal.Notify(stop, os.Interrupt)
	done := make(chan struct{})
	go func() {
		defer close(done)
		tick := time.NewTicker(100 * time.Millisecond)
		defer tick.Stop()
		previous := false
		for {
			select {
			case <-tick.C:
				active := policy.active(time.Now())
				if active != previous {
					log.Printf("BURST active=%t loss=%.2f elapsed_ms=%d packets=%d dropped=%d tcp_packets=%d tcp_dropped=%d", active, *burstLoss, time.Since(policy.started).Milliseconds(), policy.packets.Load(), policy.dropped.Load(), policy.tcpPackets.Load(), policy.tcpDropped.Load())
					previous = active
				}
				if *seconds > 0 && time.Since(policy.started) >= *seconds {
					return
				}
			case <-stop:
				return
			}
		}
	}()
	<-done
	server.Close()
}

// Local-only TURN transport fixture. It does not use production signal or host processes.
package main

import (
	"flag"
	"fmt"
	"github.com/pion/turn/v4"
	"log"
	"net"
	"os"
	"time"
)

func main() {
	host := flag.String("host", "127.0.0.1", "existing local private IPv4")
	output := flag.String("ready", "", "fixture ICE file")
	seconds := flag.Int("seconds", 90, "fixture lifetime")
	flag.Parse()
	if ip := net.ParseIP(*host); ip == nil || (!ip.IsPrivate() && !ip.IsLoopback()) {
		log.Fatal("local private/loopback address required")
	}
	if *output == "" {
		log.Fatal("ready file required")
	}
	udp, e := net.ListenPacket("udp4", net.JoinHostPort(*host, "0"))
	if e != nil {
		log.Fatal(e)
	}
	defer udp.Close()
	tcp, e := net.Listen("tcp4", net.JoinHostPort(*host, "0"))
	if e != nil {
		log.Fatal(e)
	}
	defer tcp.Close()
	const user, realm, password = "viewer-fixture", "rdpplus-fixture", "local-synthetic-only"
	key := turn.GenerateAuthKey(user, realm, password)
	generator := &turn.RelayAddressGeneratorStatic{RelayAddress: net.ParseIP(*host), Address: *host}
	relay, e := turn.NewServer(turn.ServerConfig{Realm: realm, AuthHandler: func(username, _ string, _ net.Addr) ([]byte, bool) { return key, username == user }, PacketConnConfigs: []turn.PacketConnConfig{{PacketConn: udp, RelayAddressGenerator: generator}}, ListenerConfigs: []turn.ListenerConfig{{Listener: tcp, RelayAddressGenerator: generator}}})
	if e != nil {
		log.Fatal(e)
	}
	defer relay.Close()
	text := fmt.Sprintf("rdpplus-ice-v1\nturn:%s?transport=udp\nturn:%s?transport=tcp\n%s\n%s\nall\n", udp.LocalAddr(), tcp.Addr(), user, password)
	if e := os.WriteFile(*output, []byte(text), 0600); e != nil {
		log.Fatal(e)
	}
	fmt.Println("Local synthetic TURN fixture ready")
	time.Sleep(time.Duration(*seconds) * time.Second)
}

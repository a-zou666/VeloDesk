package main

import (
	"crypto/tls"
	"encoding/json"
	"errors"
	"fmt"
	"github.com/pion/turn/v4"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// A separate opt-in fixture. The only desktop source is the synthetic test host.
func TestBrowserFixture(t *testing.T) {
	if os.Getenv("RDPPLUS_BROWSER_FIXTURE") != "1" {
		t.Skip("browser fixture")
	}
	root, _ := filepath.Abs("../..")
	dir, e := os.MkdirTemp(filepath.Join(root, "tmp"), "browser-fixture-")
	if e != nil {
		t.Fatal(e)
	}
	if e = protectDirectory(dir); e != nil {
		t.Fatal(e)
	}
	cert, pin, e := certificate()
	if e != nil {
		t.Fatal(e)
	}
	reg, _ := loadRegistry(filepath.Join(dir, "accounts.json"))
	// libwebrtc cannot reach a TURN server on loopback from its LAN-bound sockets; a LAN address lets the host relay too.
	turnIP := os.Getenv("RDPPLUS_BROWSER_TURN_IP")
	if turnIP == "" {
		turnIP = "127.0.0.1"
	}
	udp, e := net.ListenPacket("udp4", turnIP+":0")
	if e != nil {
		t.Fatal(e)
	}
	defer udp.Close()
	port := udp.LocalAddr().(*net.UDPAddr).Port
	tcp, e := net.Listen("tcp4", udp.LocalAddr().String())
	if e != nil {
		t.Fatal(e)
	}
	defer tcp.Close()
	hub := &publicHub{registry: reg, rooms: map[string]*publicRoom{}, config: publicConfig{EnrollmentToken: secret(), TurnSecret: secret(), PublicIP: turnIP, TurnPort: port}}
	generator := &turn.RelayAddressGeneratorStatic{RelayAddress: net.ParseIP(turnIP), Address: turnIP}
	relay, e := turn.NewServer(turn.ServerConfig{Realm: "rdpplus", AuthHandler: hub.turnAuth, PacketConnConfigs: []turn.PacketConnConfig{{PacketConn: udp, RelayAddressGenerator: generator}}, ListenerConfigs: []turn.ListenerConfig{{Listener: tcp, RelayAddressGenerator: generator}}})
	if e != nil {
		t.Fatal(e)
	}
	defer relay.Close()
	public := httptest.NewUnstartedServer(hub.handler())
	public.TLS = &tls.Config{Certificates: []tls.Certificate{cert}}
	public.StartTLS()
	defer public.Close()
	cfg := enrollmentConfig{Server: public.URL, Pin: pin}
	if os.Getenv("RDPPLUS_BROWSER_PUBLIC_RELAY") == "1" {
		data, err := os.ReadFile(filepath.Join(root, "output/server/public-server.json"))
		if err != nil {
			t.Fatal("public fixture configuration unavailable")
		}
		if err = json.Unmarshal(data, &cfg); err != nil {
			t.Fatal("invalid public fixture configuration")
		}
		cfg.RelayOnly = os.Getenv("RDPPLUS_BROWSER_ALLOW_DIRECT") != "1"
	}
	remote, _ := newPinnedRemote(cfg)
	d := &desktopBridge{token: secret(), root: root, dir: dir, config: cfg, remote: remote, profilePath: filepath.Join(dir, "profile.dat"), configPath: filepath.Join(dir, "server.json"), lastSeen: time.Now(), viewers: map[string]*viewerPair{}, sessions: map[string]string{}, signalExecutable: filepath.Join(root, "output/windows/rdpplus-signal.exe"), hostExecutable: filepath.Join(root, "build/native/apps/windows-host/rdpplus-media-test-host.exe")}
	if os.Getenv("RDPPLUS_BROWSER_ADMIN_FIXTURE") == "1" {
		previous := launchAdminHost
		defer func() { launchAdminHost = previous }()
		launchAdminHost = func(path, directory string, parent int) (*managedChild, error) {
			if _, err := os.Stat(filepath.Join(dir, "cancel-admin")); err == nil {
				return nil, errors.New("未启用管理员控制；可取消勾选后普通共享")
			}
			if _, err := os.Stat(filepath.Join(dir, "fail-admin")); err == nil {
				// A native initialization failure must never report successful sharing.
				return launchChild(path, directory, nil, filepath.Join(directory, "host.conf"), "--managed-parent", "0")
			}
			// Exercise the exact managed entry point at normal integrity. This
			// fixture never displays or approves a real Windows consent dialog.
			return launchChild(path, directory, nil, filepath.Join(directory, "host.conf"), "--managed-parent", fmt.Sprint(parent))
		}
	}
	b, _ := json.Marshal(cfg)
	d.syntheticClipboard = true
	if os.Getenv("RDPPLUS_BROWSER_BASELINE") == "1" {
		d.hostExecutable = filepath.Join(root, "tmp/latency-baseline-media-host.exe")
	}
	if os.Getenv("RDPPLUS_BROWSER_PUBLIC_RELAY") == "1" {
		if err := saveProfile(d.profilePath, clientProfile{Name: "Latency synthetic fixture"}); err != nil {
			t.Fatal(err)
		}
	}
	d.trayManaged = os.Getenv("RDPPLUS_BROWSER_TRAY_FIXTURE") == "1"
	os.WriteFile(d.configPath, b, 0600)
	defer d.stopSharing()
	listener, e := net.Listen("tcp4", "127.0.0.1:0")
	if e != nil {
		t.Fatal(e)
	}
	defer listener.Close()
	d.origin = "http://" + listener.Addr().String()
	server := &http.Server{Handler: d.handler()}
	go server.Serve(listener)
	defer server.Close()
	_, vault, _ := accountKeys("test-password-123", strings.Repeat("00", 32))
	box, _ := sealBox(vault, "跨端加密🙂")
	b, _ = json.Marshal(map[string]string{"url": d.origin + "/#" + d.token, "dir": dir, "server": public.URL, "pin": pin, "box": box})
	os.WriteFile(filepath.Join(root, "tmp/browser-fixture.json"), b, 0600)
	t.Log("Synthetic browser fixture ready")
	for deadline := time.Now().Add(9 * time.Minute); time.Now().Before(deadline); {
		if _, e := os.Stat(filepath.Join(dir, "done")); e == nil {
			return
		}
		time.Sleep(time.Second)
	}
	t.Fatal("browser fixture timed out")
}

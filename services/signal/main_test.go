package main

import (
	"crypto/sha256"
	"encoding/hex"
	"flag"
	"net/http"
	"net/http/httptest"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
)

func TestExchange(t *testing.T) {
	b := &broker{token: "test-token"}
	call := func(host bool, method, path, body, token string) *httptest.ResponseRecorder {
		r := httptest.NewRequest(method, path, strings.NewReader(body))
		r.Header.Set("Authorization", "Bearer "+token)
		w := httptest.NewRecorder()
		b.handler(host).ServeHTTP(w, r)
		return w
	}
	if w := call(false, "POST", "/v1/offer", "v=0\r\n", "wrong"); w.Code != 401 {
		t.Fatal(w.Code)
	}
	if w := call(false, "PUT", "/v1/answer", "v=0", "test-token"); w.Code != 404 {
		t.Fatal("client must not answer", w.Code)
	}
	w := call(false, "POST", "/v1/offer", "v=0\r\n", "test-token")
	if w.Code != 201 {
		t.Fatal(w.Code)
	}
	id := w.Body.String()
	if w := call(false, "POST", "/v1/offer", "v=0", "wrong"); w.Code != 401 {
		t.Fatal("unauthorized takeover accepted", w.Code)
	}
	if b.active.id != id {
		t.Fatal("unauthorized offer changed active session")
	}
	b.lastOffer = time.Now().Add(-time.Second)
	if w := call(false, "POST", "/v1/offer", "invalid", "test-token"); w.Code != 400 {
		t.Fatal("invalid takeover accepted", w.Code)
	}
	if b.active.id != id {
		t.Fatal("invalid offer changed active session")
	}
	w = call(false, "POST", "/v1/offer", "v=0", "test-token")
	if w.Code != 201 || w.Body.String() == id {
		t.Fatal("authenticated active session not replaced", w.Code)
	}
	if w := call(false, "DELETE", "/v1/session?id="+id, "", "test-token"); w.Code != 409 {
		t.Fatal("old client deleted new session")
	}
	id = w.Body.String()
	if w := call(true, "PUT", "/v1/answer?id=stale", "v=0", "test-token"); w.Code != 409 {
		t.Fatal("stale answer accepted")
	}
	if w := call(true, "GET", "/v1/pending", "", "test-token"); !strings.HasPrefix(w.Body.String(), id+"\n") {
		t.Fatal(w.Body.String())
	}
	if w := call(true, "PUT", "/v1/answer?id="+id, "v=0\r\nanswer", "test-token"); w.Code != 204 {
		t.Fatal(w.Code)
	}
	if w := call(false, "GET", "/v1/answer?id="+id, "", "test-token"); w.Body.String() != "v=0\r\nanswer" {
		t.Fatal(w.Body.String())
	}
	if w := call(false, "DELETE", "/v1/session?id=stale", "", "test-token"); w.Code != 409 {
		t.Fatal("stale delete accepted")
	}
	if w := call(false, "DELETE", "/v1/session?id="+id, "", "test-token"); w.Code != 204 {
		t.Fatal(w.Code)
	}
	if w := call(false, "POST", "/v1/offer", strings.Repeat("x", maxSDP+1), "test-token"); w.Code != 413 {
		t.Fatal("unbounded body", w.Code)
	}
}

func TestPendingOfferExcludeAndReconnectReservation(t *testing.T) {
	b := &broker{token: "test-token", active: &exchange{id: "old", offer: "v=0\r\n", created: time.Now()}}
	call := func(host bool, method, path string) *httptest.ResponseRecorder {
		r := httptest.NewRequest(method, path, nil)
		r.Header.Set("Authorization", "Bearer test-token")
		w := httptest.NewRecorder()
		b.handler(host).ServeHTTP(w, r)
		return w
	}
	if out := call(true, http.MethodGet, "/v1/pending?exclude=old"); out.Code != http.StatusNoContent {
		t.Fatalf("excluded pending offer status=%d", out.Code)
	}
	b.reserveReconnect("old", "ticket-hash", time.Now().Add(time.Second))
	if out := call(true, http.MethodDelete, "/v1/session?id=old"); out.Code != http.StatusConflict || b.active == nil || b.active.id != "old" {
		t.Fatalf("host delete invalidated reserved exchange: status=%d active=%v", out.Code, b.active)
	}
	if out := call(false, http.MethodDelete, "/v1/session?id=old"); out.Code != http.StatusNoContent || b.active != nil {
		t.Fatalf("explicit client disconnect did not revoke reserved exchange: status=%d", out.Code)
	}
}
func TestCertificate(t *testing.T) {
	cert, pin, err := certificate()
	if err != nil {
		t.Fatal(err)
	}
	sum := sha256.Sum256(cert.Certificate[0])
	if hex.EncodeToString(sum[:]) != pin {
		t.Fatal("wrong pin")
	}
	_, other, err := certificate()
	if err != nil || other == pin {
		t.Fatal("certificate reused")
	}
}

func TestProductionCLIRequiresServerRelayConfiguration(t *testing.T) {
	if os.Getenv("RDPPLUS_CLI_TEST") == "1" {
		for i, arg := range os.Args {
			if arg == "--" {
				os.Args = append(os.Args[:1], os.Args[i+1:]...)
				break
			}
		}
		flag.CommandLine = flag.NewFlagSet("rdpplus-signal", flag.ExitOnError)
		main()
		return
	}
	executable, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	for _, args := range [][]string{nil, {"--session-dir", filepath.Join(t.TempDir(), "session")}, {"--port", "8443"}} {
		command := exec.Command(executable, append([]string{"-test.run=^TestProductionCLIRequiresServerRelayConfiguration$", "--"}, args...)...)
		command.Env = append(os.Environ(), "RDPPLUS_CLI_TEST=1")
		output, err := command.CombinedOutput()
		if err == nil {
			t.Fatalf("CLI accepted a request without relay configuration: %v", args)
		}
		if len(args) > 0 && args[0] == "--port" {
			if !strings.Contains(string(output), "flag provided but not defined: -port") {
				t.Fatalf("legacy port flag is still available: %s", output)
			}
		} else if !strings.Contains(string(output), "--public-config") {
			t.Fatalf("missing relay configuration did not explain how to proceed: %s", output)
		}
	}
}

func TestConcurrentTakeover(t *testing.T) {
	b := &broker{token: "test-token", active: &exchange{id: "old", offer: "v=0", created: time.Now()}}
	var wg sync.WaitGroup
	codes := make(chan int, 20)
	for i := 0; i < 20; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			r := httptest.NewRequest("POST", "/v1/offer", strings.NewReader("v=0"))
			r.Header.Set("Authorization", "Bearer test-token")
			w := httptest.NewRecorder()
			b.handler(false).ServeHTTP(w, r)
			codes <- w.Code
		}()
	}
	wg.Wait()
	close(codes)
	accepted := 0
	for code := range codes {
		if code == 201 {
			accepted++
		} else if code != 429 {
			t.Fatal("unexpected concurrent result", code)
		}
	}
	if accepted != 1 || b.active.id == "old" {
		t.Fatal("takeover was not serialized", accepted)
	}
}

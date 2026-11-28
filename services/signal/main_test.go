package main

import (
	"crypto/sha256"
	"encoding/hex"
	"net/http/httptest"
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

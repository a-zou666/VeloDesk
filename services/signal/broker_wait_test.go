package main

import (
	"context"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"
)

func signalRequest(ctx context.Context, h *publicHub, method, path, token, body, ticket string, wait bool) *httptest.ResponseRecorder {
	req := httptest.NewRequest(method, path, strings.NewReader(body)).WithContext(ctx)
	req.Header.Set("Authorization", "Bearer "+token)
	if ticket != "" {
		req.Header.Set("X-VeloDesk-Access", ticket)
	}
	if wait {
		req.Header.Set("Prefer", "wait=5")
	}
	out := httptest.NewRecorder()
	h.handler().ServeHTTP(out, req)
	return out
}

func TestBrokerWait(t *testing.T) {
	pair, host, id := secret(), secret(), secret()
	token := clientCapability(pair)
	room := &publicRoom{broker: &broker{token: token, sealed: true}, hostToken: host, expires: time.Now().Add(time.Minute)}
	hub := &publicHub{rooms: map[string]*publicRoom{id: room}}
	q := "?room=" + id
	pending := "/h/v1/pending" + q
	wait := func(ctx context.Context, path, auth string) <-chan *httptest.ResponseRecorder {
		done := make(chan *httptest.ResponseRecorder, 1)
		go func() { done <- signalRequest(ctx, hub, "GET", path, auth, "", "", true) }()
		select {
		case out := <-done:
			t.Fatalf("wait returned before notification: %d %s", out.Code, path)
		case <-time.After(80 * time.Millisecond):
		}
		return done
	}
	receive := func(done <-chan *httptest.ResponseRecorder) *httptest.ResponseRecorder {
		select {
		case out := <-done:
			return out
		case <-time.After(500 * time.Millisecond):
			t.Fatal("waiter missed wakeup")
		}
		return nil
	}
	post := func(method, path, auth, body string, status int) string {
		start := time.Now()
		out := signalRequest(context.Background(), hub, method, path, auth, body, "", false)
		if out.Code != status || time.Since(start) > 500*time.Millisecond {
			t.Fatalf("%s blocked or failed, code=%d elapsed=%s", path, out.Code, time.Since(start))
		}
		return out.Body.String()
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	offer := sealSDP(pair, "offer", secret(), "v=0\r\ns=offer\r\n")
	pendingWait := wait(ctx, pending, host)
	exchangeID := post("POST", "/v1/offer"+q, token, offer, 201)
	if out := receive(pendingWait); out.Code != 200 || out.Body.String() != exchangeID+"\n"+offer {
		t.Fatalf("pending wake: %d", out.Code)
	}
	answerPath := "/v1/answer" + q + "&id=" + exchangeID
	answerWait := wait(ctx, answerPath, token)
	answer := sealSDP(pair, "answer", exchangeID, "v=0\r\ns=answer\r\n")
	post("PUT", "/h"+answerPath, host, answer, 204)
	if out := receive(answerWait); out.Code != 200 || out.Body.String() != answer {
		t.Fatalf("answer wake: %d", out.Code)
	}
	start := time.Now()
	if out := signalRequest(ctx, hub, "GET", answerPath, token, "", "", true); out.Code != 200 || time.Since(start) > 500*time.Millisecond {
		t.Fatal("ready answer not returned immediately")
	}
	cancelled := wait(ctx, pending, host)
	cancel()
	receive(cancelled)
	start = time.Now()
	out := signalRequest(context.Background(), hub, "GET", pending, host, "", "", true)
	if elapsed := time.Since(start); out.Code != http.StatusNoContent || elapsed < 4900*time.Millisecond || elapsed > 5500*time.Millisecond || out.Body.Len() != 0 {
		t.Fatalf("wait timeout %d elapsed=%s", out.Code, elapsed)
	}
	revokeWait := wait(context.Background(), pending, host)
	post("DELETE", "/h/v1/unregister"+q, host, "", 204)
	if out := receive(revokeWait); out.Code == 200 {
		t.Fatal("revoked room returned an offer")
	}
}

func TestBrokerWaitReplacement(t *testing.T) {
	pair, host, room := secret(), secret(), secret()
	token := clientCapability(pair)
	b := &broker{token: token, sealed: true}
	hub := &publicHub{rooms: map[string]*publicRoom{room: {broker: b, hostToken: host, expires: time.Now().Add(time.Minute)}}}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	offer := func() string {
		out := signalRequest(ctx, hub, "POST", "/v1/offer?room="+room, token, sealSDP(pair, "offer", secret(), "v=0\r\ns=offer\r\n"), "", false)
		if out.Code != 201 {
			t.Fatalf("offer: %d", out.Code)
		}
		return out.Body.String()
	}
	first := offer()
	done := make(chan int, 1)
	go func() {
		done <- signalRequest(ctx, hub, "GET", "/v1/answer?room="+room+"&id="+first, token, "", "", true).Code
	}()
	select {
	case code := <-done:
		t.Fatalf("answer returned early: %d", code)
	case <-time.After(100 * time.Millisecond):
	}
	b.mu.Lock()
	b.lastOffer = time.Time{}
	b.mu.Unlock()
	if offer() == first {
		t.Fatal("replacement reused ID")
	}
	select {
	case code := <-done:
		if code != 409 {
			t.Fatalf("replaced exchange: %d", code)
		}
	case <-time.After(500 * time.Millisecond):
		t.Fatal("stale answer waiter blocked after takeover")
	}
}

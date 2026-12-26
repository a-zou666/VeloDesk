package main

import (
	"encoding/json"
	"net/http/httptest"
	"strings"
	"sync"
	"testing"
	"time"
)

type registryLockWriter struct {
	*httptest.ResponseRecorder
	registry *registry
	t        *testing.T
}

func (w *registryLockWriter) check() {
	if !w.registry.mu.TryLock() {
		w.t.Fatal("registry mutex held during HTTP response")
	}
	w.registry.mu.Unlock()
}

func (w *registryLockWriter) Write(data []byte) (int, error) {
	w.check()
	return w.ResponseRecorder.Write(data)
}
func (w *registryLockWriter) WriteHeader(status int) {
	w.check()
	w.ResponseRecorder.WriteHeader(status)
}

func TestRegistryResponseOutsideLock(t *testing.T) {
	r, err := loadRegistry("")
	if err != nil {
		t.Fatal(err)
	}
	h := &publicHub{registry: r}
	for _, action := range []string{"grant-capabilities", "devices"} {
		w := &registryLockWriter{httptest.NewRecorder(), r, t}
		req := httptest.NewRequest("POST", "/v2/action", strings.NewReader("{\"action\":\""+action+"\"}"))
		h.handler().ServeHTTP(w, req)
		if w.Body.Len() == 0 {
			t.Fatal("missing response")
		}
	}
}

func TestRegistryConcurrentRegisterCommit(t *testing.T) {
	r, err := loadRegistry("")
	if err != nil {
		t.Fatal(err)
	}
	h := &publicHub{registry: r}
	var wg sync.WaitGroup
	start := make(chan struct{})
	results := make(chan int, 2)
	for i := 0; i < 2; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			body, err := json.Marshal(registryRequest{Action: "register", Username: "concurrent", Password: tokenHash(secret()), Salt: tokenHash(secret())})
			if err != nil {
				t.Error(err)
				return
			}
			req := httptest.NewRequest("POST", "/v2/action", strings.NewReader(string(body)))
			out := httptest.NewRecorder()
			<-start
			h.handler().ServeHTTP(out, req)
			results <- out.Code
		}()
	}
	close(start)
	wg.Wait()
	close(results)
	count := map[int]int{}
	for result := range results {
		count[result]++
	}
	if count[200] != 1 || count[409] != 1 || len(r.disk.Accounts) != 1 || len(r.disk.Logins) != 1 {
		t.Fatal("concurrent registrations did not commit exactly once")
	}
}

func TestGrantBoxBudgetAndSweep(t *testing.T) {
	r, err := loadRegistry("")
	if err != nil {
		t.Fatal(err)
	}
	now := time.Now().Unix()
	r.online["device"] = &devicePresence{Until: now + 30}
	full := strings.Repeat("x", 8192)
	n := maxGrantBoxBytes / len(full)
	ids := make([]string, n+1)
	for i := range ids {
		id := secret()
		ids[i] = id
		r.disk.Grants[id] = &grantRecord{ID: id, Device: "device", Expires: now + 10}
		if ok := r.publishBoxesLocked("device", map[string]string{id: full}, false, now); ok != (i < n) {
			t.Fatalf("incorrect quota at %d", i)
		}
	}
	if r.grantBytes != maxGrantBoxBytes || len(r.grantBoxes) != n {
		t.Fatal("budget overflow")
	}
	if !r.publishBoxesLocked("device", map[string]string{ids[0]: "x"}, false, now) || r.grantBytes != maxGrantBoxBytes-len(full)+1 {
		t.Fatal("replacement counted twice")
	}
	r.disk.Grants[ids[0]].Expires = now
	delete(r.disk.Grants, ids[1])
	r.sweepGrantBoxesLocked(now)
	if r.grantBytes != (n-2)*len(full) || len(r.grantBoxes) != n-2 {
		t.Fatal("expired/orphaned boxes retained")
	}
	if !r.publishBoxesLocked("device", map[string]string{ids[0]: full, ids[n]: full}, true, now) || r.grantBytes != len(full) || r.grantBoxes[ids[0]] != "" {
		t.Fatal("expired box republished or rotation retained previous payloads")
	}
	r.sweepGrantBoxesLocked(now + 30)
	if r.grantBytes != 0 || len(r.grantBoxes) != 0 {
		t.Fatal("sweep leaked ciphertext")
	}
}

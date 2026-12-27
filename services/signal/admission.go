package main

import (
	"errors"
	"io"
	"net/http"
	"time"
)

// Expires limits the first offer only. Once bound, the broker owns the
// exchange lifetime. Parent prevents a pending resume from taking over a
// different exchange after a disconnect or replacement.
type admissionRecord struct {
	Device, Room, AuthType, Origin string
	Revision                       int64
	GrantRevision                  int64
	Expires                        time.Time
	Consumed                       bool
	Exchange, Parent               string
	ReservationHash                string
	pendingChildHash               string
	broker                         *broker
}

func (a *admissionRecord) live(now time.Time) bool {
	if a == nil {
		return false
	}
	if a.Exchange == "" {
		return now.Before(a.Expires) && (a.Parent == "" || a.broker.hasExchange(a.Parent, now))
	}
	return a.Consumed && (a.broker == nil || a.broker.hasExchange(a.Exchange, now))
}

// Owner admissions are attached to one login, not every login for the user.
func (r *registry) principalValidLocked(a *admissionRecord, now time.Time) bool {
	d := r.disk.Devices[a.Device]
	if d == nil || !d.HostEnabled || d.Revision != a.Revision {
		return false
	}
	switch a.AuthType {
	case "owner":
		login := r.disk.Logins[a.Origin]
		return login.User != "" && login.User == d.Owner && login.Expires > now.Unix()
	case "grant":
		g := r.disk.Grants[a.Origin]
		return g != nil && g.Device == d.ID && g.Expires > now.Unix() && d.GrantRevision == a.GrantRevision
	case "guest":
		return true
	}
	return false
}

func (r *registry) pruneAdmissionsLocked(now time.Time) {
	for token, grant := range r.admissions {
		if !grant.live(now) {
			delete(r.admissions, token)
		}
	}
}

// Called under registry.mu on logout and from room maintenance. Revoke the
// media path too, but only if the invalid principal still owns this exchange.
func (r *registry) sweepAdmissionsLocked(h *publicHub, now time.Time) {
	r.pruneAdmissionsLocked(now)
	for token, a := range r.admissions {
		if r.principalValidLocked(a, now) {
			continue
		}
		delete(r.admissions, token)
		if a.Exchange != "" && a.broker != nil {
			h.mu.Lock()
			if room := h.rooms[a.Room]; room != nil && room.broker == a.broker && a.broker.hasExchange(a.Exchange, now) {
				h.revokeRoomLocked(a.Room)
			}
			h.mu.Unlock()
		}
	}
}

func (r *registry) issueAdmissionLocked(device, room string, revision int64, authType, origin string) (string, int64, error) {
	d := r.disk.Devices[device]
	if d == nil || !d.HostEnabled || !validRoomID(room) || revision < 0 || revision != d.Revision || authType == "" {
		return "", 0, errors.New("invalid admission binding")
	}
	ticket := secret()
	expires := time.Now().Add(30 * time.Second)
	a := &admissionRecord{Device: device, Room: room, Revision: revision, GrantRevision: d.GrantRevision, AuthType: authType, Origin: origin, Expires: expires}
	if p := r.online[device]; p != nil && p.Room == room && p.instance != nil {
		a.broker = p.instance.broker
	}
	r.admissions[tokenHash(ticket)] = a
	return ticket, expires.Unix(), nil
}

func (r *registry) admissionForLocked(room, ticket string, now time.Time) (*admissionRecord, bool) {
	if !validRoomID(ticket) {
		return nil, false
	}
	a := r.admissions[tokenHash(ticket)]
	if !a.live(now) || a.Room != room {
		return nil, false
	}
	d := r.disk.Devices[a.Device]
	if d == nil || !d.HostEnabled || d.Revision != a.Revision {
		return nil, false
	}
	return a, true
}

// Every network use must also match the exact published broker and a
// still-valid principal. This includes ICE and the post-body offer check.
func (r *registry) clientAdmissionLocked(room *publicRoom, id, ticket string) (*admissionRecord, bool) {
	now := time.Now()
	a, ok := r.admissionForLocked(id, ticket, now)
	if !ok || a.broker == nil || a.broker != room.broker || a.Device != room.device ||
		a.Revision != room.revision || !r.principalValidLocked(a, now) {
		return nil, false
	}
	return a, true
}

func (r *registry) allowClient(room *publicRoom, id, ticket string, req *http.Request) bool {
	r.mu.Lock()
	defer r.mu.Unlock()
	a, ok := r.clientAdmissionLocked(room, id, ticket)
	if !ok {
		return false
	}
	switch {
	case req.Method == http.MethodPost && req.URL.Path == "/v1/offer":
		return !a.Consumed
	case req.Method == http.MethodGet && req.URL.Path == "/v1/ice":
		return true
	case req.Method == http.MethodPost && req.URL.Path == "/v1/resume":
		return a.AuthType != "owner" && a.ownsExchange(req.URL.Query().Get("id"))
	case req.Method == http.MethodGet && req.URL.Path == "/v1/answer",
		req.Method == http.MethodDelete && req.URL.Path == "/v1/session":
		return a.ownsExchange(req.URL.Query().Get("id"))
	default:
		return false
	}
}

func (r *registry) admitOffer(w http.ResponseWriter, req *http.Request, room *publicRoom, id, ticket string) {
	body, err := io.ReadAll(http.MaxBytesReader(w, req.Body, maxSDP))
	if err != nil {
		http.Error(w, "Body too large", http.StatusRequestEntityTooLarge)
		return
	}
	r.mu.Lock()
	a, ok := r.clientAdmissionLocked(room, id, ticket)
	if !ok || !a.reserve() {
		r.mu.Unlock()
		http.Error(w, "Access ticket rejected", http.StatusForbidden)
		return
	}
	status, result := room.broker.offer(string(body), a)
	if status != http.StatusCreated {
		a.Consumed = false
		room.broker.releaseReconnect(a.Parent)
	}
	r.mu.Unlock()
	writeOffer(w, status, result)
}

// A guest or saved device can change quality without replaying a PIN or
// exposing its saved credential. Only the current holder can renew it.
func (r *registry) resumeHolder(w http.ResponseWriter, room *publicRoom, id, ticket, session string) {
	r.mu.Lock()
	a, ok := r.clientAdmissionLocked(room, id, ticket)
	if !ok || a.AuthType == "owner" || !a.ownsExchange(session) {
		r.mu.Unlock()
		http.Error(w, "Stale session", http.StatusForbidden)
		return
	}
	fresh, expires, err := r.resumeAdmissionLocked(a)
	r.mu.Unlock()
	if err != nil {
		http.Error(w, "Admission unavailable", http.StatusInternalServerError)
		return
	}
	writeRegistryJSON(w, map[string]any{"accessTicket": fresh, "expiresAt": expires})
}

func (r *registry) resumeAdmissionLocked(a *admissionRecord) (string, int64, error) {
	fresh, expires, err := r.issueAdmissionLocked(a.Device, a.Room, a.Revision, a.AuthType, a.Origin)
	if err != nil {
		return "", 0, err
	}
	// A retry supersedes the previous ticket, even if its shorter broker
	// reservation has already expired. Never revoke a bound exchange.
	if prior := r.admissions[a.pendingChildHash]; prior != nil && prior.Parent == a.Exchange && prior.Exchange == "" {
		delete(r.admissions, a.pendingChildHash)
	}
	a.pendingChildHash = tokenHash(fresh)
	next := r.admissions[a.pendingChildHash]
	next.Parent, next.broker = a.Exchange, a.broker
	next.ReservationHash = a.pendingChildHash
	a.broker.reserveReconnect(a.Exchange, next.ReservationHash, time.Now().Add(15*time.Second))
	return fresh, expires, nil
}

// Called with registry.mu held. The broker commits a reservation only
// after SDP validation and the replacement rate limit have passed.
func (a *admissionRecord) reserve() bool {
	if a.Consumed {
		return false
	}
	a.Consumed = true
	return true
}

func (a *admissionRecord) bind(exchange string) bool {
	if !a.Consumed || a.Exchange != "" || !validRoomID(exchange) || !time.Now().Before(a.Expires) {
		return false
	}
	a.Exchange = exchange
	a.Parent = ""
	return true
}

func (a *admissionRecord) ownsExchange(exchange string) bool {
	return a.Consumed && a.Exchange != "" && a.Exchange == exchange
}

func (r *registry) reserveAdmission(room, ticket string) (*admissionRecord, bool) {
	r.mu.Lock()
	defer r.mu.Unlock()
	a, ok := r.admissionForLocked(room, ticket, time.Now())
	if !ok || !a.reserve() {
		return nil, false
	}
	copy := *a
	return &copy, true
}

func (r *registry) bindAdmission(room, ticket, exchange string) bool {
	r.mu.Lock()
	defer r.mu.Unlock()
	a, ok := r.admissionForLocked(room, ticket, time.Now())
	return ok && a.bind(exchange)
}

func (r *registry) validateExchangeAdmission(room, ticket, exchange string) bool {
	r.mu.Lock()
	defer r.mu.Unlock()
	a, ok := r.admissionForLocked(room, ticket, time.Now())
	return ok && a.ownsExchange(exchange)
}

func (r *registry) revokeAdmissionsLocked(device string) {
	for token, a := range r.admissions {
		if a != nil && a.Device == device {
			delete(r.admissions, token)
		}
	}
}

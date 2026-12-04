package main

import (
	"crypto/sha256"
	"crypto/subtle"
	"embed"
	"encoding/json"
	"io/fs"
	"log"
	"net"
	"net/http"
	"strconv"
	"strings"
	"sync"
	"time"
)

//go:embed web/dist
var website embed.FS

const loginCookie = "remote_desk_admin"
const loginDuration = 8 * time.Hour

type admin struct {
	relay    *relay
	user     string
	password [32]byte
	mu       sync.Mutex
	sessions map[string]time.Time
}

func newAdmin(gateway *relay, user, password string) http.Handler {
	a := &admin{relay: gateway, user: user, password: sha256.Sum256([]byte(password)),
		sessions: make(map[string]time.Time)}
	mux := http.NewServeMux()
	mux.HandleFunc("POST /api/admin/login", a.login)
	mux.HandleFunc("POST /api/admin/logout", a.require(a.logout))
	mux.HandleFunc("GET /api/admin/keys", a.require(a.keys))
	mux.HandleFunc("POST /api/admin/keys", a.require(a.createKey))
	mux.HandleFunc("DELETE /api/admin/keys/{id}", a.require(a.revokeKey))
	mux.HandleFunc("GET /api/admin/shares", a.require(a.shares))
	mux.HandleFunc("DELETE /api/admin/shares/{id}", a.require(a.stopShare))
	mux.HandleFunc("GET /api/admin/usage", a.require(a.usage))
	mux.HandleFunc("GET /api/admin/transport", a.require(a.transport))
	mux.HandleFunc("PUT /api/admin/transport", a.require(a.updateTransport))
	dist, err := fs.Sub(website, "web/dist")
	if err != nil {
		panic(err)
	}
	mux.Handle("GET /", http.FileServer(http.FS(dist)))
	return http.HandlerFunc(func(w http.ResponseWriter, req *http.Request) {
		w.Header().Set("X-Content-Type-Options", "nosniff")
		w.Header().Set("Content-Security-Policy", "default-src 'self'; style-src 'self' 'unsafe-inline'; frame-ancestors 'none'")
		if strings.HasPrefix(req.URL.Path, "/api/") {
			w.Header().Set("Cache-Control", "no-store")
		}
		if origin := req.Header.Get("Origin"); req.Method != http.MethodGet && origin != "" &&
			origin != "https://"+req.Host {
			writeJSON(w, http.StatusForbidden, map[string]string{"error": "cross_origin"})
			return
		}
		mux.ServeHTTP(w, req)
	})
}

type transportSettings struct {
	Mode transportMode `json:"mode"`
}

func (a *admin) transport(w http.ResponseWriter, req *http.Request) {
	mode, err := a.relay.store.transport()
	if err != nil {
		internal(w, err)
		return
	}
	writeJSON(w, http.StatusOK, transportSettings{Mode: mode})
}

func (a *admin) updateTransport(w http.ResponseWriter, req *http.Request) {
	var value transportSettings
	if !readJSON(w, req, &value) {
		return
	}
	if value.Mode != transportTCP && value.Mode != transportKCP {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid transport"})
		return
	}
	if err := a.relay.store.setTransport(value.Mode); err != nil {
		internal(w, err)
		return
	}
	writeJSON(w, http.StatusOK, value)
}

func writeJSON(w http.ResponseWriter, status int, body any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.WriteHeader(status)
	json.NewEncoder(w).Encode(body)
}

func readJSON(w http.ResponseWriter, req *http.Request, body any) bool {
	decoder := json.NewDecoder(http.MaxBytesReader(w, req.Body, 8192))
	decoder.DisallowUnknownFields()
	if err := decoder.Decode(body); err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid_request"})
		return false
	}
	return true
}

func empty(w http.ResponseWriter, req *http.Request) {
	w.WriteHeader(http.StatusNoContent)
}

func internal(w http.ResponseWriter, err error) {
	log.Printf("admin: %v", err)
	writeJSON(w, http.StatusInternalServerError, map[string]string{"error": "internal"})
}

func (a *admin) require(handler http.HandlerFunc) http.HandlerFunc {
	return func(w http.ResponseWriter, req *http.Request) {
		cookie, err := req.Cookie(loginCookie)
		if err == nil {
			a.mu.Lock()
			expiration := a.sessions[cookie.Value]
			if !expiration.After(time.Now()) {
				delete(a.sessions, cookie.Value)
			}
			a.mu.Unlock()
			if expiration.After(time.Now()) {
				handler(w, req)
				return
			}
		}
		writeJSON(w, http.StatusUnauthorized, map[string]string{"error": "login_required"})
	}
}

func (a *admin) login(w http.ResponseWriter, req *http.Request) {
	ip, _, _ := net.SplitHostPort(req.RemoteAddr)
	a.relay.mu.Lock()
	allowed := a.relay.allowAttempt("admin:" + ip)
	a.relay.mu.Unlock()
	if !allowed {
		writeJSON(w, http.StatusTooManyRequests, map[string]string{"error": "rate_limited"})
		return
	}
	var input struct{ User, Password string }
	if !readJSON(w, req, &input) {
		return
	}
	digest := sha256.Sum256([]byte(input.Password))
	if subtle.ConstantTimeCompare(a.password[:], digest[:]) != 1 || input.User != a.user {
		writeJSON(w, http.StatusUnauthorized, map[string]string{"error": "credentials"})
		return
	}
	token, err := randomToken(32)
	if err != nil {
		internal(w, err)
		return
	}
	now := time.Now()
	a.mu.Lock()
	for key, until := range a.sessions {
		if !until.After(now) {
			delete(a.sessions, key)
		}
	}
	a.sessions[token] = now.Add(loginDuration)
	a.mu.Unlock()
	http.SetCookie(w, &http.Cookie{Name: loginCookie, Value: token, Path: "/api/admin/", HttpOnly: true,
		Secure: true, SameSite: http.SameSiteStrictMode, MaxAge: int(loginDuration.Seconds())})
	empty(w, req)
}

func (a *admin) logout(w http.ResponseWriter, req *http.Request) {
	cookie, _ := req.Cookie(loginCookie)
	a.mu.Lock()
	delete(a.sessions, cookie.Value)
	a.mu.Unlock()
	http.SetCookie(w, &http.Cookie{Name: loginCookie, Path: "/api/admin/", MaxAge: -1,
		HttpOnly: true, Secure: true, SameSite: http.SameSiteStrictMode})
	empty(w, req)
}

func (a *admin) keys(w http.ResponseWriter, req *http.Request) {
	list, err := a.relay.store.keys()
	if err != nil {
		internal(w, err)
		return
	}
	writeJSON(w, http.StatusOK, list)
}

func (a *admin) createKey(w http.ResponseWriter, req *http.Request) {
	var input struct{ Name string }
	if !readJSON(w, req, &input) {
		return
	}
	input.Name = strings.TrimSpace(input.Name)
	if len(input.Name) == 0 || len(input.Name) > 160 {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid_name"})
		return
	}
	key, token, err := a.relay.store.newKey(input.Name)
	if err != nil {
		internal(w, err)
		return
	}
	writeJSON(w, http.StatusCreated, struct {
		keyInfo
		Token string `json:"token"`
	}{key, token})
}

func (a *admin) revokeKey(w http.ResponseWriter, req *http.Request) {
	id, err := strconv.ParseInt(req.PathValue("id"), 10, 64)
	if err != nil || id < 1 {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid_key"})
		return
	}
	if err := a.relay.revoke(id); err != nil {
		if databaseError(err) {
			internal(w, err)
		} else {
			writeJSON(w, http.StatusNotFound, map[string]string{"error": "key_missing"})
		}
		return
	}
	empty(w, req)
}

func (a *admin) shares(w http.ResponseWriter, req *http.Request) {
	writeJSON(w, http.StatusOK, a.relay.live())
}

func (a *admin) stopShare(w http.ResponseWriter, req *http.Request) {
	if err := a.relay.stop(req.PathValue("id")); err != nil {
		writeJSON(w, http.StatusNotFound, map[string]string{"error": "share_missing"})
		return
	}
	empty(w, req)
}

func (a *admin) usage(w http.ResponseWriter, req *http.Request) {
	query := req.URL.Query()
	var id int64
	var from, until string
	if value := query.Get("key"); value != "" {
		number, err := strconv.ParseInt(value, 10, 64)
		if err != nil || number < 1 {
			writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid_key"})
			return
		}
		id = number
	}
	for _, bound := range []struct {
		name string
		dst  *string
		days int
	}{{"from", &from, 0}, {"through", &until, 1}} {
		if value := query.Get(bound.name); value != "" {
			date, err := time.Parse(time.DateOnly, value)
			if err != nil {
				writeJSON(w, http.StatusBadRequest, map[string]string{"error": "invalid_date"})
				return
			}
			*bound.dst = date.AddDate(0, 0, bound.days).Format(time.RFC3339)
		}
	}
	list, err := a.relay.store.history(id, from, until)
	if err != nil {
		internal(w, err)
		return
	}
	writeJSON(w, http.StatusOK, list)
}

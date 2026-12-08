package main

import (
	"bufio"
	"crypto/rand"
	"crypto/tls"
	"encoding/base64"
	"errors"
	"fmt"
	"io"
	"log"
	"math/big"
	"net"
	"slices"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"
	"unicode/utf8"
)

const frameLimit = 32 * 1024

type transportMode string

const (
	transportTCP transportMode = "tcp"
	transportKCP transportMode = "kcp"
)

type endpoint struct {
	net.Conn
	reader *bufio.Reader
	kcp    bool
	dataMu sync.Mutex
	close  sync.Once
}

func (e *endpoint) write(line string) error {
	e.SetWriteDeadline(time.Now().Add(5 * time.Second))
	_, err := io.WriteString(e.Conn, line+"\n")
	e.SetWriteDeadline(time.Time{})
	return err
}

func (e *endpoint) abort() {
	e.close.Do(func() {
		if secure, ok := e.Conn.(*tls.Conn); ok {
			if e.kcp {
				// KCP has no transport-level FIN. Send TLS close_notify on orderly shutdown.
				secure.Close()
				return
			}
			secure.NetConn().Close()
			return
		}
		e.Close()
	})
}

type share struct {
	id         string
	code       string
	keyID      int64
	host       string
	invitation string
	startedAt  string
	control    *endpoint
	kcp        bool
	directIP   string
	directIPv6 []string
	dualStack  bool
	directPin  string
	writeMu    sync.Mutex
	tunnels    map[string]*tunnel
	files      map[string]*fileStream
}

type tunnel struct {
	id        string
	token     string
	share     *share
	viewer    *endpoint
	viewerKey int64
	host      *endpoint
	attached  chan struct{}
	startedAt string
	reason    string
	direct    bool
	port      string
	toHost    atomic.Int64
	toViewer  atomic.Int64
}

type attemptWindow struct {
	count int
	until time.Time
}

type relay struct {
	store    *store
	mu       sync.Mutex
	shares   map[string]*share
	offers   map[string]*tunnel
	attempts map[string]attemptWindow
}

func newRelay(db *store) *relay {
	return &relay{store: db, shares: make(map[string]*share), offers: make(map[string]*tunnel),
		attempts: make(map[string]attemptWindow)}
}

func (r *relay) serve(listener net.Listener) error {
	return r.serveTransport(listener, false)
}

func (r *relay) serveTransport(listener net.Listener, kcp bool) error {
	for {
		conn, err := listener.Accept()
		if err != nil {
			return err
		}
		go r.handle(&endpoint{Conn: conn, reader: bufio.NewReaderSize(conn, frameLimit), kcp: kcp})
	}
}

func (r *relay) handle(peer *endpoint) {
	transferred := false
	defer func() {
		if !transferred {
			peer.abort()
		}
	}()
	peer.SetDeadline(time.Now().Add(10 * time.Second))
	line, err := peer.reader.ReadSlice('\n')
	if err != nil {
		return
	}
	fields := strings.Fields(string(line))
	peer.SetDeadline(time.Time{})
	if len(fields) < 2 || fields[0] != "RD1" {
		peer.write("ERR protocol")
		return
	}
	switch {
	case !peer.kcp && fields[1] == "REGISTER" && (len(fields) == 5 || len(fields) == 6 && fields[5] == "KCP"):
		r.register(peer, fields[2], fields[3], fields[4], len(fields) == 6, "", "", "")
	case !peer.kcp && fields[1] == "REGISTER" && len(fields) == 9 && fields[5] == "KCP" && fields[6] == "DIRECT":
		r.register(peer, fields[2], fields[3], fields[4], true, fields[7], "", fields[8])
	case !peer.kcp && fields[1] == "REGISTER" && len(fields) == 10 && fields[5] == "KCP" && fields[6] == "DIRECT2":
		r.register(peer, fields[2], fields[3], fields[4], true, fields[7], fields[8], fields[9])
	case fields[1] == "JOIN" && (len(fields) == 4 || !peer.kcp && len(fields) == 5 && fields[4] == "AUTO"):
		r.join(peer, fields[2], fields[3], len(fields) == 5, false, "")
	case !peer.kcp && fields[1] == "JOIN" && len(fields) == 5 && (fields[4] == "DIRECT" || fields[4] == "DIRECT2"):
		r.join(peer, fields[2], fields[3], false, false, fields[4])
	case peer.kcp && fields[1] == "JOIN" && len(fields) == 5 && fields[4] == "KCP":
		r.join(peer, fields[2], fields[3], false, true, "")
	case fields[1] == "ATTACH" && len(fields) == 3:
		transferred = r.attach(peer, fields[2], "")
	case !peer.kcp && fields[1] == "ATTACH" && len(fields) == 5 && fields[3] == "DIRECT":
		transferred = r.attach(peer, fields[2], fields[4])
	case !peer.kcp && fields[1] == "FILE" && len(fields) == 6:
		transferred = r.attachFile(peer, fields[2], fields[3], fields[4], fields[5])
	default:
		peer.write("ERR protocol")
	}
}

func (r *relay) register(peer *endpoint, key, hostField, invitationField string, kcp bool, directIP, ipv6Field, directPin string) {
	host, hostErr := base64.RawURLEncoding.DecodeString(hostField)
	invite, inviteErr := base64.RawURLEncoding.DecodeString(invitationField)
	if hostErr != nil || inviteErr != nil || len(host) < 1 || len(host) > 128 ||
		!utf8.Valid(host) || len(invite) == 0 || !utf8.Valid(invite) {
		peer.write("ERR protocol")
		return
	}
	if directPin != "" && (directAddress(directIP) == "" || len(directPin) != 64 ||
		strings.ContainsFunc(directPin, func(ch rune) bool { return !strings.ContainsRune("0123456789abcdefABCDEF", ch) })) {
		peer.write("ERR protocol")
		return
	}
	ipv6, valid := parseDirectIPv6(ipv6Field)
	if !valid {
		peer.write("ERR protocol")
		return
	}
	id, err := randomToken(12)
	if err != nil {
		peer.write("ERR unavailable")
		return
	}
	registered := &share{id: id, host: string(host), invitation: invitationField, startedAt: timestamp(),
		control: peer, kcp: kcp, directIP: directAddress(directIP), directIPv6: ipv6, dualStack: ipv6Field != "",
		directPin: directPin, tunnels: make(map[string]*tunnel)}
	registered.writeMu.Lock()
	r.mu.Lock()
	registered.keyID, err = r.store.authenticate(key)
	if err != nil {
		r.mu.Unlock()
		registered.writeMu.Unlock()
		reportAuthError(peer, err)
		return
	}
	for tries := 0; tries < 10; tries++ {
		number, randomErr := rand.Int(rand.Reader, big.NewInt(100000000))
		if randomErr != nil {
			break
		}
		candidate := fmt.Sprintf("%08d", number.Int64())
		if r.shares[candidate] == nil {
			registered.code = candidate
			r.shares[candidate] = registered
			break
		}
	}
	r.mu.Unlock()
	if registered.code == "" {
		registered.writeMu.Unlock()
		peer.write("ERR unavailable")
		return
	}
	defer r.stopShare(registered, "host_stopped")
	err = peer.write("OK " + registered.code)
	registered.writeMu.Unlock()
	if err != nil {
		return
	}
	for {
		peer.SetReadDeadline(time.Now().Add(75 * time.Second))
		line, err := peer.reader.ReadSlice('\n')
		if err != nil || strings.TrimSpace(string(line)) != "PING" {
			return
		}
	}
}

func reportAuthError(peer *endpoint, err error) {
	if databaseError(err) {
		log.Printf("authenticate: %v", err)
		peer.write("ERR unavailable")
		return
	}
	peer.write("ERR key")
}

func (r *relay) join(peer *endpoint, key, code string, negotiate, preferKCP bool, directMode string) {
	direct := directMode != ""
	token, err := randomToken(24)
	if err != nil {
		peer.write("ERR unavailable")
		return
	}
	var ticket string
	if direct {
		ticket, err = randomToken(24)
		if err != nil {
			peer.write("ERR unavailable")
			return
		}
	}
	id, err := randomToken(12)
	if err != nil {
		peer.write("ERR unavailable")
		return
	}
	r.mu.Lock()
	ip, _, _ := net.SplitHostPort(peer.RemoteAddr().String())
	if !r.allowAttempt(ip) {
		r.mu.Unlock()
		peer.write("ERR rate")
		return
	}
	keyID, err := r.store.authenticate(key)
	if err != nil {
		r.mu.Unlock()
		reportAuthError(peer, err)
		return
	}
	registered := r.shares[code]
	if registered == nil {
		r.mu.Unlock()
		peer.write("ERR code")
		return
	}
	if len(registered.tunnels) >= 8 {
		r.mu.Unlock()
		peer.write("ERR full")
		return
	}
	if direct && registered.directPin == "" {
		r.mu.Unlock()
		peer.write("ERR direct")
		return
	}
	if peer.kcp && !registered.kcp {
		r.mu.Unlock()
		peer.write("ERR transport")
		return
	}
	if negotiate || peer.kcp && !preferKCP {
		mode, err := r.store.transport()
		if err != nil {
			r.mu.Unlock()
			peer.write("ERR unavailable")
			return
		}
		if peer.kcp && mode != transportKCP {
			r.mu.Unlock()
			peer.write("ERR transport")
			return
		}
		if negotiate && mode == transportKCP && registered.kcp {
			r.mu.Unlock()
			peer.write("USE KCP")
			return
		}
	}
	current := &tunnel{id: id, token: token, share: registered, viewer: peer, viewerKey: keyID,
		attached: make(chan struct{}), startedAt: timestamp(), direct: direct}
	r.offers[token], registered.tunnels[id] = current, current
	r.mu.Unlock()
	defer r.finishTunnel(current)

	registered.writeMu.Lock()
	offer := "OFFER " + token
	if direct {
		offer += " DIRECT " + ticket
	} else if peer.kcp {
		offer += " KCP"
	}
	err = registered.control.write(offer)
	registered.writeMu.Unlock()
	if err != nil {
		peer.write("ERR offline")
		r.stopShare(registered, "host_offline")
		return
	}
	attachTimeout := 12 * time.Second
	if direct {
		attachTimeout = 3 * time.Second
	}
	timer := time.NewTimer(attachTimeout)
	defer timer.Stop()
	select {
	case <-current.attached:
	case <-timer.C:
		peer.write("ERR timeout")
		return
	}
	r.mu.Lock()
	host, reason := current.host, current.reason
	r.mu.Unlock()
	if host == nil || reason != "" {
		return
	}
	if direct {
		current.coordinateDirect(ticket, directMode == "DIRECT2")
		return
	}
	if peer.write("OK "+registered.invitation) != nil {
		return
	}
	current.copy()
}

func (r *relay) allowAttempt(ip string) bool {
	now := time.Now()
	for address, window := range r.attempts {
		if !now.Before(window.until) {
			delete(r.attempts, address)
		}
	}
	window, found := r.attempts[ip]
	if !found {
		window.until = now.Add(time.Minute)
	}
	if window.count >= 30 {
		return false
	}
	window.count++
	r.attempts[ip] = window
	return true
}

func (r *relay) attach(peer *endpoint, token, port string) bool {
	r.mu.Lock()
	current := r.offers[token]
	if current != nil && (current.viewer.kcp != peer.kcp || current.direct != (port != "")) {
		r.mu.Unlock()
		peer.write("ERR transport")
		return false
	}
	if port != "" {
		number, err := strconv.ParseUint(port, 10, 16)
		if err != nil || number == 0 {
			r.mu.Unlock()
			peer.write("ERR protocol")
			return false
		}
	}
	delete(r.offers, token)
	if current != nil {
		current.host = peer
		current.port = port
	}
	r.mu.Unlock()
	if current == nil {
		peer.write("ERR offer")
		return false
	}
	if peer.write("OK") != nil {
		r.mu.Lock()
		if current.reason == "" {
			current.reason = "host_attach_failed"
		}
		r.mu.Unlock()
	}
	close(current.attached)
	return true
}

func directAddress(value string) string {
	ip := net.ParseIP(value).To4()
	if ip == nil || !ip.IsGlobalUnicast() {
		return ""
	}
	return ip.String()
}

func parseDirectIPv6(field string) ([]string, bool) {
	if field == "" || field == "-" {
		return nil, true
	}
	addresses := strings.Split(field, ",")
	if len(addresses) > 2 {
		return nil, false
	}
	var candidates []string
	for _, value := range addresses {
		address := directIPv6Address(value)
		if address == "" {
			return nil, false
		}
		if len(candidates) == 0 || address != candidates[0] {
			candidates = append(candidates, address)
		}
	}
	return candidates, true
}

func directIPv6Address(value string) string {
	ip := net.ParseIP(value)
	if ip == nil || ip.To4() != nil || !(ip[0]&0xe0 == 0x20 || ip.IsPrivate()) {
		return ""
	}
	return ip.String()
}

func (t *tunnel) directOffer(ticket, observed string, dualStack bool) string {
	ipv4 := []string{t.share.directIP}
	if address := directAddress(observed); address != "" && address != ipv4[0] {
		ipv4 = append(ipv4, address)
	}
	suffix := " " + t.share.directPin + " " + ticket
	if !dualStack {
		public := "-"
		if len(ipv4) > 1 {
			public = net.JoinHostPort(ipv4[1], t.port)
		}
		return "DIRECT " + t.share.invitation + " " + net.JoinHostPort(ipv4[0], t.port) + " " + public + suffix
	}
	ipv6 := t.share.directIPv6
	if address := directIPv6Address(observed); t.share.dualStack && address != "" && !slices.Contains(ipv6, address) {
		ipv6 = append(slices.Clone(ipv6), address)
	}
	var candidates []string
	for index := 0; index < max(len(ipv4), len(ipv6)); index++ {
		if index < len(ipv6) {
			candidates = append(candidates, net.JoinHostPort(ipv6[index], t.port))
		}
		if index < len(ipv4) {
			candidates = append(candidates, net.JoinHostPort(ipv4[index], t.port))
		}
	}
	return "DIRECT2 " + t.share.invitation + " " + strings.Join(candidates, ",") + suffix
}

func (t *tunnel) coordinateDirect(ticket string, dualStack bool) {
	observed, _, _ := net.SplitHostPort(t.share.control.RemoteAddr().String())
	if t.viewer.write(t.directOffer(ticket, observed, dualStack)) != nil {
		return
	}
	t.viewer.SetReadDeadline(time.Now().Add(6 * time.Second))
	line, err := t.viewer.reader.ReadSlice('\n')
	if err != nil || string(line) != "READY\n" {
		return
	}
	t.viewer.SetReadDeadline(time.Time{})
	// The sockets only carry the session lifetime. The desktop stream goes directly between peers.
	done := make(chan struct{})
	go func() {
		t.host.reader.ReadByte()
		t.viewer.abort()
		close(done)
	}()
	t.viewer.reader.ReadByte()
	t.host.abort()
	<-done
}

type meteredWriter struct {
	dst   io.Writer
	count *atomic.Int64
}

func (w meteredWriter) Write(data []byte) (int, error) {
	count, err := w.dst.Write(data)
	w.count.Add(int64(count))
	return count, err
}

func (t *tunnel) copy() {
	hostReader, viewerReader := io.Reader(t.host.reader), io.Reader(t.viewer.reader)
	hostWriter, viewerWriter := io.Writer(t.host), io.Writer(t.viewer)
	if t.viewer.kcp {
		hostReader, viewerReader = &kcpDataReader{peer: t.host}, &kcpDataReader{peer: t.viewer}
		hostWriter, viewerWriter = kcpDataWriter{t.host}, kcpDataWriter{t.viewer}
		stop := make(chan struct{})
		defer close(stop)
		go t.host.keepDataAlive(stop)
		go t.viewer.keepDataAlive(stop)
	}
	done := make(chan struct{}, 2)
	go func() {
		io.Copy(meteredWriter{dst: hostWriter, count: &t.toHost}, viewerReader)
		done <- struct{}{}
	}()
	go func() {
		io.Copy(meteredWriter{dst: viewerWriter, count: &t.toViewer}, hostReader)
		done <- struct{}{}
	}()
	<-done
	t.viewer.abort()
	t.host.abort()
	<-done
}

func (r *relay) finishTunnel(t *tunnel) {
	r.mu.Lock()
	delete(r.offers, t.token)
	delete(t.share.tunnels, t.id)
	host, reason := t.host, t.reason
	filePeers := t.share.detachIdleFiles(t.viewerKey)
	r.mu.Unlock()
	closePeers(filePeers)
	if host == nil {
		return
	}
	host.abort()
	if reason == "" {
		reason = "connection_closed"
	}
	if err := r.store.record(usage{Session: t.id, KeyID: t.share.keyID, Host: t.share.host, StartedAt: t.startedAt,
		EndedAt: timestamp(), ToHost: t.toHost.Load(), ToViewer: t.toViewer.Load(), Reason: reason}); err != nil {
		log.Printf("record session %s: %v", t.id, err)
	}
}

func (r *relay) detachShareLocked(s *share, reason string) []*endpoint {
	if r.shares[s.code] != s {
		return nil
	}
	delete(r.shares, s.code)
	peers := []*endpoint{s.control}
	peers = append(peers, s.detachFiles(func(*fileStream) bool { return true })...)
	for _, t := range s.tunnels {
		peers = append(peers, r.detachTunnelLocked(t, reason)...)
	}
	return peers
}

func (r *relay) detachTunnelLocked(t *tunnel, reason string) []*endpoint {
	delete(r.offers, t.token)
	delete(t.share.tunnels, t.id)
	t.reason = reason
	if t.host != nil {
		return []*endpoint{t.viewer, t.host}
	}
	close(t.attached)
	return []*endpoint{t.viewer}
}

func closePeers(peers []*endpoint) {
	for _, peer := range peers {
		peer.abort()
	}
}

func (r *relay) stopShare(s *share, reason string) {
	r.mu.Lock()
	peers := r.detachShareLocked(s, reason)
	r.mu.Unlock()
	closePeers(peers)
}

func (r *relay) stop(id string) error {
	r.mu.Lock()
	for _, s := range r.shares {
		if s.id == id {
			peers := r.detachShareLocked(s, "admin_stopped")
			r.mu.Unlock()
			closePeers(peers)
			return nil
		}
	}
	r.mu.Unlock()
	return errors.New("share not found")
}

func (r *relay) revoke(id int64) error {
	r.mu.Lock()
	if err := r.store.revoke(id); err != nil {
		r.mu.Unlock()
		return err
	}
	var peers []*endpoint
	for _, s := range r.shares {
		if s.keyID == id {
			peers = append(peers, r.detachShareLocked(s, "key_revoked")...)
			continue
		}
		for _, t := range s.tunnels {
			if t.viewerKey == id {
				peers = append(peers, r.detachTunnelLocked(t, "key_revoked")...)
			}
		}
		peers = append(peers, s.detachIdleFiles(id)...)
	}
	r.mu.Unlock()
	closePeers(peers)
	return nil
}

type liveShare struct {
	ID        string `json:"id"`
	KeyID     int64  `json:"keyId"`
	Host      string `json:"host"`
	StartedAt string `json:"startedAt"`
	Viewers   int    `json:"viewers"`
	ToHost    int64  `json:"toHost"`
	ToViewer  int64  `json:"toViewer"`
}

func (r *relay) live() []liveShare {
	r.mu.Lock()
	defer r.mu.Unlock()
	result := []liveShare{}
	for _, s := range r.shares {
		item := liveShare{ID: s.id, KeyID: s.keyID, Host: s.host, StartedAt: s.startedAt}
		for _, t := range s.tunnels {
			if t.host != nil {
				item.Viewers++
			}
			item.ToHost += t.toHost.Load()
			item.ToViewer += t.toViewer.Load()
		}
		result = append(result, item)
	}
	return result
}

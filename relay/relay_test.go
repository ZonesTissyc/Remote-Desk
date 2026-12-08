package main

import (
	"bufio"
	"encoding/base64"
	"fmt"
	"io"
	"net"
	"path/filepath"
	"strings"
	"testing"
	"time"

	kcp "github.com/xtaci/kcp-go/v5"
)

type testPeer struct {
	net.Conn
	reader *bufio.Reader
	test   *testing.T
}

func dialTestPeer(t *testing.T, address string) testPeer {
	t.Helper()
	conn, err := net.DialTimeout("tcp", address, time.Second)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { conn.Close() })
	conn.SetDeadline(time.Now().Add(3 * time.Second))
	return testPeer{Conn: conn, reader: bufio.NewReader(conn), test: t}
}

func (p testPeer) send(data string) {
	p.test.Helper()
	if _, err := io.WriteString(p.Conn, data); err != nil {
		p.test.Fatal(err)
	}
}

func (p testPeer) line(prefix string) string {
	p.test.Helper()
	line, err := p.reader.ReadString('\n')
	if err != nil || !strings.HasPrefix(line, prefix) {
		p.test.Fatalf("response %q, error %v; expected %q", line, err, prefix)
	}
	return strings.TrimSpace(strings.TrimPrefix(line, prefix))
}

func (p testPeer) data(expected string) {
	p.test.Helper()
	buffer := make([]byte, len(expected))
	if _, err := io.ReadFull(p.reader, buffer); err != nil || string(buffer) != expected {
		p.test.Fatalf("received %q, error %v; expected %q", buffer, err, expected)
	}
}

func TestTwoViewersAndRevocation(t *testing.T) {
	db, err := openStore(filepath.Join(t.TempDir(), "test.sqlite"))
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.db.Close() })
	key, token, err := db.newKey("Group A")
	if err != nil {
		t.Fatal(err)
	}
	viewerKey, anotherToken, err := db.newKey("Controller")
	if err != nil {
		t.Fatal(err)
	}
	gateway := newRelay(db)
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { listener.Close() })
	go gateway.serve(listener)
	address := listener.Addr().String()
	owner := dialTestPeer(t, address)
	host := base64.RawURLEncoding.EncodeToString([]byte("test-host"))
	invitation := base64.RawURLEncoding.EncodeToString([]byte("<E>test</E>"))
	owner.send(fmt.Sprintf("RD1 REGISTER %s %s %s\n", token, host, invitation))
	code := owner.line("OK ")
	fallback := dialTestPeer(t, address)
	fallback.send(fmt.Sprintf("RD1 JOIN %s %s DIRECT\n", anotherToken, code))
	fallback.line("ERR direct")
	outsider := dialTestPeer(t, address)
	outsider.send(fmt.Sprintf("RD1 JOIN invalid-key %s\n", code))
	outsider.line("ERR key")

	join := func(key string) (testPeer, testPeer) {
		viewer := dialTestPeer(t, address)
		viewer.send(fmt.Sprintf("RD1 JOIN %s %s\n", key, code))
		offer := owner.line("OFFER ")
		hostTunnel := dialTestPeer(t, address)
		hostTunnel.send("RD1 ATTACH " + offer + "\n")
		hostTunnel.line("OK")
		if actual := viewer.line("OK "); actual != invitation {
			t.Fatalf("wrong invitation: %q", actual)
		}
		replay := dialTestPeer(t, address)
		replay.send("RD1 ATTACH " + offer + "\n")
		replay.line("ERR offer")
		return viewer, hostTunnel
	}

	first, firstHost := join(anotherToken)
	second, secondHost := join(token)
	first.send("keyboard")
	firstHost.data("keyboard")
	secondHost.send("desktop")
	second.data("desktop")
	pending := dialTestPeer(t, address)
	pending.send(fmt.Sprintf("RD1 JOIN %s %s\n", anotherToken, code))
	pendingOffer := owner.line("OFFER ")
	if err := gateway.revoke(viewerKey.ID); err != nil {
		t.Fatal(err)
	}
	for _, peer := range []testPeer{first, firstHost, pending} {
		if _, err := peer.reader.ReadByte(); err != io.EOF {
			t.Fatalf("controller key revocation should close its connections; got %v", err)
		}
	}
	stale := dialTestPeer(t, address)
	stale.send("RD1 ATTACH " + pendingOffer + "\n")
	stale.line("ERR offer")
	rejected := dialTestPeer(t, address)
	rejected.send(fmt.Sprintf("RD1 JOIN %s %s\n", anotherToken, code))
	rejected.line("ERR key")
	second.send("mouse")
	secondHost.data("mouse")

	if err := gateway.revoke(key.ID); err != nil {
		t.Fatal(err)
	}
	if _, err := second.reader.ReadByte(); err != io.EOF {
		t.Fatalf("revocation should close the live viewer; got %v", err)
	}
	retry := dialTestPeer(t, address)
	retry.send(fmt.Sprintf("RD1 JOIN %s %s\n", token, code))
	retry.line("ERR key")

	until := time.Now().Add(time.Second)
	for {
		records, err := db.history(key.ID, "", "")
		if err != nil {
			t.Fatal(err)
		}
		if len(records) == 2 {
			var forward, backward int64
			for _, usage := range records {
				forward += usage.ToHost
				backward += usage.ToViewer
			}
			if forward != int64(len("keyboard")+len("mouse")) || backward != int64(len("desktop")) {
				t.Fatalf("usage mismatch: sent %d, received %d", forward, backward)
			}
			break
		}
		if time.Now().After(until) {
			t.Fatal("closed tunnels were not recorded")
		}
		time.Sleep(10 * time.Millisecond)
	}
}

func TestDirectSessionCoordinatesAndRevokes(t *testing.T) {
	for _, match := range []struct{ name, registration, join, response string }{
		{"IPv4", "DIRECT 192.168.20.3", "DIRECT", "192.168.20.3:31000 -"},
		{"dual stack", "DIRECT2 192.168.20.3 fd00::3,2001:db8::3", "DIRECT2", "[fd00::3]:31000,192.168.20.3:31000,[2001:db8::3]:31000"},
		{"new viewer", "DIRECT 192.168.20.3", "DIRECT2", "192.168.20.3:31000"},
		{"old viewer", "DIRECT2 192.168.20.3 fd00::3", "DIRECT", "192.168.20.3:31000 -"},
		{"IPv4 only with new viewer", "DIRECT2 192.168.20.3 -", "DIRECT2", "192.168.20.3:31000"},
	} {
		t.Run(match.name, func(t *testing.T) {
			checkDirectSession(t, match.registration, match.join, match.response)
		})
	}
}

func checkDirectSession(t *testing.T, registration, join, candidates string) {
	t.Helper()
	db, err := openStore(filepath.Join(t.TempDir(), "direct.sqlite"))
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.db.Close() })
	_, hostKey, err := db.newKey("Host")
	if err != nil {
		t.Fatal(err)
	}
	key, viewerKey, err := db.newKey("Viewer")
	if err != nil {
		t.Fatal(err)
	}
	gateway := newRelay(db)
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { listener.Close() })
	go gateway.serve(listener)
	address := listener.Addr().String()
	pin := strings.Repeat("a", 64)
	host := dialTestPeer(t, address)
	host.send(fmt.Sprintf("RD1 REGISTER %s aG9zdA aW52aXRl KCP %s %s\n", hostKey, registration, pin))
	code := host.line("OK ")
	viewer := dialTestPeer(t, address)
	viewer.send(fmt.Sprintf("RD1 JOIN %s %s %s\n", viewerKey, code, join))
	offer := strings.Fields(host.line("OFFER "))
	if len(offer) != 3 || offer[1] != "DIRECT" || offer[2] == offer[0] {
		t.Fatalf("unexpected direct offer: %v", offer)
	}
	wrong := dialTestPeer(t, address)
	wrong.send("RD1 ATTACH " + offer[0] + "\n")
	wrong.line("ERR transport")
	guard := dialTestPeer(t, address)
	guard.send("RD1 ATTACH " + offer[0] + " DIRECT 31000\n")
	guard.line("OK")
	if got := viewer.line(join + " "); got != "aW52aXRl "+candidates+" "+pin+" "+offer[2] {
		t.Fatalf("unexpected direct response: %s", got)
	}
	viewer.send("READY\n")
	if err := gateway.revoke(key.ID); err != nil {
		t.Fatal(err)
	}
	for _, peer := range []testPeer{viewer, guard} {
		if _, err := peer.reader.ReadByte(); err != io.EOF {
			t.Fatalf("revocation did not close direct coordination: %v", err)
		}
	}
}

func TestDirectIPv6Addresses(t *testing.T) {
	for _, address := range []string{"::1", "::", "fe80::1", "fe80::1%3", "ff02::1", "::ffff:192.168.31.160",
		"fd00::1,fd00::2,fd00::3", "fd00::1,"} {
		if _, ok := parseDirectIPv6(address); ok {
			t.Errorf("accepted invalid candidate list %q", address)
		}
	}
	if got, ok := parseDirectIPv6("FD00:0::1,fd00::1"); !ok || len(got) != 1 || got[0] != "fd00::1" {
		t.Fatalf("unexpected canonical candidates: %v, %t", got, ok)
	}
}

func TestDirectOfferObservedAddress(t *testing.T) {
	connection := tunnel{port: "31000", share: &share{invitation: "invite", directIP: "192.168.20.3",
		directIPv6: []string{"fd00::3", "2001:db8::3"}, dualStack: true, directPin: "fingerprint"}}
	for _, match := range []struct {
		address    string
		dualStack  bool
		candidates string
	}{
		{"2001:db8::4", true, "DIRECT2 invite [fd00::3]:31000,192.168.20.3:31000,[2001:db8::3]:31000,[2001:db8::4]:31000"},
		{"2001:db8::3", true, "DIRECT2 invite [fd00::3]:31000,192.168.20.3:31000,[2001:db8::3]:31000"},
		{"198.51.100.3", true, "DIRECT2 invite [fd00::3]:31000,192.168.20.3:31000,[2001:db8::3]:31000,198.51.100.3:31000"},
		{"2001:db8::4", false, "DIRECT invite 192.168.20.3:31000 -"},
	} {
		if got := connection.directOffer("ticket", match.address, match.dualStack); got != match.candidates+" fingerprint ticket" {
			t.Errorf("unexpected offer with observed address %s: %s", match.address, got)
		}
	}
}

func TestIndependentFileStream(t *testing.T) {
	db, err := openStore(filepath.Join(t.TempDir(), "files.sqlite"))
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.db.Close() })
	_, token, err := db.newKey("Host")
	if err != nil {
		t.Fatal(err)
	}
	other, viewerKey, err := db.newKey("Controller")
	if err != nil {
		t.Fatal(err)
	}
	_, outsiderKey, err := db.newKey("Unconnected")
	if err != nil {
		t.Fatal(err)
	}
	gateway := newRelay(db)
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { listener.Close() })
	go gateway.serve(listener)
	address := listener.Addr().String()
	control := dialTestPeer(t, address)
	control.send("RD1 REGISTER " + token + " aG9zdA aW52aXRl\n")
	code := control.line("OK ")
	ticket := strings.Repeat("a", 48)
	fileCommand := func(key, role string) string {
		return fmt.Sprintf("RD1 FILE %s %s %s %s\n", key, code, ticket, role)
	}
	early := dialTestPeer(t, address)
	early.send(fileCommand(token, "SEND"))
	early.line("ERR code")

	viewer := dialTestPeer(t, address)
	viewer.send("RD1 JOIN " + viewerKey + " " + code + "\n")
	host := dialTestPeer(t, address)
	host.send("RD1 ATTACH " + control.line("OFFER ") + "\n")
	host.line("OK")
	viewer.line("OK ")

	outsider := dialTestPeer(t, address)
	outsider.send(fileCommand(outsiderKey, "RECV"))
	outsider.line("ERR code")
	receiver := dialTestPeer(t, address)
	receiver.send(fileCommand(viewerKey, "RECV"))
	sender := dialTestPeer(t, address)
	sender.send(fileCommand(token, "SEND"))
	sender.line("OK")
	receiver.line("OK")
	replay := dialTestPeer(t, address)
	replay.send(fileCommand(viewerKey, "RECV"))
	replay.line("ERR role")
	receiver.send("OFFSET 5\n")
	sender.line("OFFSET 5")
	sender.send("\x00\xff remainder")
	receiver.data("\x00\xff remainder")
	viewer.send("keyboard")
	host.data("keyboard")

	otherViewer := dialTestPeer(t, address)
	otherViewer.send("RD1 JOIN " + token + " " + code + "\n")
	otherHost := dialTestPeer(t, address)
	otherHost.send("RD1 ATTACH " + control.line("OFFER ") + "\n")
	otherHost.line("OK")
	otherViewer.line("OK ")

	if err := gateway.revoke(other.ID); err != nil {
		t.Fatal(err)
	}
	for _, side := range []testPeer{sender, receiver} {
		if _, err := side.reader.ReadByte(); err != io.EOF {
			t.Fatalf("file stream stayed open after key revocation: %v", err)
		}
	}
	otherViewer.send("still-connected")
	otherHost.data("still-connected")
}

func TestTransportSwitch(t *testing.T) {
	path := filepath.Join(t.TempDir(), "transport.sqlite")
	db, err := openStore(path)
	if err != nil {
		t.Fatal(err)
	}
	defer db.db.Close()
	if mode, err := db.transport(); err != nil || mode != transportTCP {
		t.Fatalf("new database transport = %q, %v", mode, err)
	}
	_, token, err := db.newKey("Transport test")
	if err != nil {
		t.Fatal(err)
	}
	tcp, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer tcp.Close()
	udp, err := kcp.ListenWithOptions(tcp.Addr().String(), nil, 0, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer udp.Close()
	gateway := newRelay(db)
	go gateway.serve(tcp)
	go gateway.serveTransport(kcpRelayListener{udp}, true)

	address := tcp.Addr().String()
	owner := dialTestPeer(t, address)
	defer owner.Close()
	owner.send("RD1 REGISTER " + token + " aG9zdA aW52aXRl KCP\n")
	join := "RD1 JOIN " + token + " " + owner.line("OK ")
	tcpViewer := dialTestPeer(t, address)
	defer tcpViewer.Close()
	tcpViewer.send(join + " AUTO\n")
	tcpHost := dialTestPeer(t, address)
	defer tcpHost.Close()
	tcpHost.send("RD1 ATTACH " + owner.line("OFFER ") + "\n")
	tcpHost.line("OK")
	tcpViewer.line("OK aW52aXRl")

	if err := db.setTransport(transportKCP); err != nil {
		t.Fatal(err)
	}
	reopened, err := openStore(path)
	if err != nil {
		t.Fatal(err)
	}
	mode, err := reopened.transport()
	reopened.db.Close()
	if err != nil || mode != transportKCP {
		t.Fatalf("persisted transport = %q, %v", mode, err)
	}
	negotiation := dialTestPeer(t, address)
	defer negotiation.Close()
	negotiation.send(join + " AUTO\n")
	negotiation.line("USE KCP")

	dialKCP := func() testPeer {
		conn, err := kcp.DialWithOptions(address, nil, 0, 0)
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { conn.Close() })
		conn.SetMtu(1200)
		conn.SetDeadline(time.Now().Add(3 * time.Second))
		return testPeer{Conn: conn, reader: bufio.NewReader(conn), test: t}
	}
	viewer := dialKCP()
	defer viewer.Close()
	viewer.send(join + "\n")
	offer, suffix, ok := strings.Cut(owner.line("OFFER "), " ")
	if !ok || suffix != "KCP" {
		t.Fatalf("KCP offer has invalid suffix %q", suffix)
	}
	wrong := dialTestPeer(t, address)
	defer wrong.Close()
	wrong.send("RD1 ATTACH " + offer + "\n")
	wrong.line("ERR transport")
	host := dialKCP()
	defer host.Close()
	host.send("RD1 ATTACH " + offer + "\n")
	host.line("OK")
	viewer.line("OK aW52aXRl")

	viewer.send("\x00\x00\x00\x05input")
	host.data("\x00\x05input")
	host.send("\x00\x05frame")
	viewer.data("\x00\x05frame")
	tcpHost.send("TCP still live")
	tcpViewer.data("TCP still live")

	if err := db.setTransport(transportTCP); err != nil {
		t.Fatal(err)
	}
	host.send("\x00\x05frame")
	viewer.data("\x00\x05frame")
	viewer.send("\xff\xff")

	defaultViewer := dialKCP()
	defer defaultViewer.Close()
	defaultViewer.send(join + "\n")
	defaultViewer.line("ERR transport")
	overrideViewer := dialKCP()
	defer overrideViewer.Close()
	overrideViewer.send(join + " KCP\n")
	overrideOffer, suffix, ok := strings.Cut(owner.line("OFFER "), " ")
	if !ok || suffix != "KCP" {
		t.Fatalf("explicit KCP offer has invalid suffix %q", suffix)
	}
	overrideHost := dialKCP()
	defer overrideHost.Close()
	overrideHost.send("RD1 ATTACH " + overrideOffer + "\n")
	overrideHost.line("OK")
	overrideViewer.line("OK aW52aXRl")
	overrideHost.send("\x00\x05frame")
	overrideViewer.data("\x00\x05frame")
}

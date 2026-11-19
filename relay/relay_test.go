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
	_, anotherToken, err := db.newKey("Group B")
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
	outsider := dialTestPeer(t, address)
	outsider.send(fmt.Sprintf("RD1 JOIN %s %s\n", anotherToken, code))
	outsider.line("ERR code")

	join := func() (testPeer, testPeer) {
		viewer := dialTestPeer(t, address)
		viewer.send(fmt.Sprintf("RD1 JOIN %s %s\n", token, code))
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

	first, firstHost := join()
	second, secondHost := join()
	first.send("keyboard")
	firstHost.data("keyboard")
	secondHost.send("desktop")
	second.data("desktop")
	first.Conn.Close()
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

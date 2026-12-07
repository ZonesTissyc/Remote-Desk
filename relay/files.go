package main

import (
	"encoding/hex"
	"io"
	"net"
	"time"
)

type fileStream struct {
	sender   *endpoint
	receiver *endpoint
	ready    chan struct{}
}

// All share and file endpoint changes are protected by relay.mu.
func (s *share) hasViewer() bool {
	for _, t := range s.tunnels {
		if t.host != nil && t.reason == "" {
			return true
		}
	}
	return false
}

func (s *share) detachFiles() []*endpoint {
	var peers []*endpoint
	for _, stream := range s.files {
		if stream.sender != nil {
			peers = append(peers, stream.sender)
		}
		if stream.receiver != nil {
			peers = append(peers, stream.receiver)
		}
	}
	clear(s.files)
	return peers
}

func (r *relay) attachFile(peer *endpoint, key, code, token, role string) bool {
	if len(token) != 48 || (role != "SEND" && role != "RECV") {
		peer.write("ERR protocol")
		return false
	}
	if _, err := hex.DecodeString(token); err != nil {
		peer.write("ERR protocol")
		return false
	}
	ip, _, _ := net.SplitHostPort(peer.RemoteAddr().String())
	r.mu.Lock()
	if !r.allowAttempt("files:" + ip) {
		r.mu.Unlock()
		peer.write("ERR rate")
		return false
	}
	keyID, err := r.store.authenticate(key)
	if err != nil {
		r.mu.Unlock()
		reportAuthError(peer, err)
		return false
	}
	s := r.shares[pairIndex(keyID, code)]
	if s == nil || !s.hasViewer() {
		r.mu.Unlock()
		peer.write("ERR code")
		return false
	}
	if s.files == nil {
		s.files = make(map[string]*fileStream)
	}
	stream := s.files[token]
	first := stream == nil
	if first {
		if len(s.files) >= 8 {
			r.mu.Unlock()
			peer.write("ERR full")
			return false
		}
		stream = &fileStream{ready: make(chan struct{})}
		s.files[token] = stream
	}
	slot := &stream.receiver
	if role == "SEND" {
		slot = &stream.sender
	}
	if *slot != nil {
		r.mu.Unlock()
		peer.write("ERR role")
		return false
	}
	*slot = peer
	if !first {
		close(stream.ready)
	}
	r.mu.Unlock()

	if first {
		r.forwardFile(s, token, stream, peer)
	}
	return true
}

func (r *relay) forwardFile(s *share, token string, stream *fileStream, first *endpoint) {
	timeout := time.NewTimer(20 * time.Second)
	defer timeout.Stop()
	defer first.abort()

	select {
	case <-stream.ready:
	case <-timeout.C:
	}

	r.mu.Lock()
	sender, receiver := stream.sender, stream.receiver
	live := r.shares[s.index] == s && s.files[token] == stream
	if sender == nil || receiver == nil {
		if s.files[token] == stream {
			delete(s.files, token)
		}
		r.mu.Unlock()
		first.write("ERR timeout")
		return
	}
	r.mu.Unlock()

	defer func() {
		r.mu.Lock()
		if s.files[token] == stream {
			delete(s.files, token)
		}
		r.mu.Unlock()
		sender.abort()
		receiver.abort()
	}()
	if !live || sender.write("OK") != nil || receiver.write("OK") != nil {
		return
	}
	done := make(chan struct{}, 2)
	go func() {
		io.Copy(receiver, sender.reader)
		done <- struct{}{}
	}()
	go func() {
		io.Copy(sender, receiver.reader)
		done <- struct{}{}
	}()
	<-done
	sender.abort()
	receiver.abort()
	<-done
}

package main

import (
	"encoding/binary"
	"io"
	"net"
	"time"

	kcp "github.com/xtaci/kcp-go/v5"
)

const (
	maxDataFrame = 32 * 1024
	endDataFrame = 65535
	dataIdle     = 40 * time.Second
)

type kcpRelayListener struct {
	*kcp.Listener
}

func (l kcpRelayListener) Accept() (net.Conn, error) {
	conn, err := l.AcceptKCP()
	if err != nil {
		return nil, err
	}
	conn.SetMtu(1200)
	conn.SetWindowSize(512, 512)
	conn.SetNoDelay(1, 10, 2, 0)
	// Send ACKs promptly so senders can advance their congestion windows without waiting for a timer tick.
	conn.SetACKNoDelay(true)
	return conn, nil
}

// The encrypted KCP data stream uses two-byte lengths. An empty frame is a heartbeat.
type kcpDataReader struct {
	peer      *endpoint
	remaining int
}

func (r *kcpDataReader) Read(data []byte) (int, error) {
	if len(data) == 0 {
		return 0, nil
	}
	for r.remaining == 0 {
		var header [2]byte
		r.peer.SetReadDeadline(time.Now().Add(dataIdle))
		if _, err := io.ReadFull(r.peer.reader, header[:]); err != nil {
			return 0, err
		}
		r.remaining = int(binary.BigEndian.Uint16(header[:]))
		if r.remaining == endDataFrame {
			return 0, io.EOF
		}
		if r.remaining > maxDataFrame {
			return 0, io.ErrUnexpectedEOF
		}
	}
	n, err := r.peer.reader.Read(data[:min(len(data), r.remaining)])
	r.remaining -= n
	return n, err
}

type kcpDataWriter struct{ peer *endpoint }

func (w kcpDataWriter) Write(data []byte) (int, error) {
	if len(data) > maxDataFrame {
		return 0, io.ErrShortBuffer
	}
	var frame [maxDataFrame + 2]byte
	binary.BigEndian.PutUint16(frame[:], uint16(len(data)))
	copy(frame[2:], data)
	w.peer.dataMu.Lock()
	defer w.peer.dataMu.Unlock()
	w.peer.SetWriteDeadline(time.Now().Add(dataIdle))
	n, err := w.peer.Write(frame[:len(data)+2])
	return max(0, n-2), err
}

func (e *endpoint) keepDataAlive(done <-chan struct{}) {
	ticker := time.NewTicker(10 * time.Second)
	defer ticker.Stop()
	for {
		select {
		case <-done:
			return
		case <-ticker.C:
			if _, err := (kcpDataWriter{e}).Write(nil); err != nil {
				e.abort()
				return
			}
		}
	}
}

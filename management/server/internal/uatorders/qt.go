package uatorders

import (
	"errors"
	"io"
	"net"
	"path/filepath"
	"strings"
	"sync"
	"time"
)

// The admin reader never writes to the socket. One response is one complete
// prefix. A disconnected writer cannot leave a previous success on screen.
type qtMirror struct {
	mu      sync.Mutex
	rank    int
	first   Event
	blocked bool
}

var invalidQt = errors.New("Qt 核对会话记录缺失、冲突或回退，请核对原单")
var unavailableQt = errors.New("Qt 核对会话不可用，请核对批次和客户端连接")

func (b *Batch) readQt() (*Report, error) {
	m := b.mirror
	m.mu.Lock()
	defer m.mu.Unlock()
	conn, err := net.DialTimeout("unix", filepath.Join(b.dir, "orders.sock"), time.Second)
	if err != nil {
		return nil, unavailableQt
	}
	defer conn.Close()
	if conn.SetReadDeadline(time.Now().Add(time.Second)) != nil {
		return nil, unavailableQt
	}
	data, err := io.ReadAll(io.LimitReader(conn, 2049))
	if err != nil || len(data) > 2048 {
		return nil, unavailableQt
	}
	return b.parseQt(string(data))
}

func (b *Batch) parseQt(frame string) (*Report, error) {
	lines := strings.Split(frame, "\n")
	h := strings.Split(lines[0], "\t")
	vendor := b.vendors[0]
	// Origin is fixed by deployment, never inferred from an incoming frame.
	// A replay must not be displayed as a current simulator session.
	var version string
	switch b.source {
	case "qt":
		version = "UAT1"
	case "qt-simulator":
		version = "UAT1SIM"
	case "qt-replay":
		version = "UAT1REPLAY"
	default:
		return nil, invalidQt
	}
	if len(h) != 4 || h[0] != version || h[1] != b.run || h[2] != vendor || lines[len(lines)-1] != "" {
		return nil, invalidQt
	}
	if b.source == "qt-replay" && h[3] != "WAITING" && h[3] != "WORKING" && h[3] != "CANCELED" {
		return nil, invalidQt
	}
	// The offline Qt listener opens before the login and market-state checks.
	// Repeated startup observations are valid only before the first decision.
	if h[3] == "STARTING" {
		if b.source != "qt" || b.mirror.rank != 0 || len(lines) != 2 {
			return nil, invalidQt
		}
		return &Report{Run: b.run, Source: b.source, Stage: h[3], Pinned: true, Orders: make(map[string][]History)}, nil
	}
	if (b.mirror.blocked && h[3] != "BLOCKED") || (h[3] == "BLOCKED" && b.mirror.rank > 1) {
		return nil, invalidQt
	}
	rank := map[string]int{"BLOCKED": 1, "WAITING": 1, "INSERTING": 2, "WORKING": 3, "CANCELING": 4, "CANCELED": 5}[h[3]]
	groups := (rank - 1) / 2
	if rank == 0 || rank < b.mirror.rank || len(lines) != 2+3*groups {
		return nil, invalidQt
	}
	r := &Report{Run: b.run, Source: b.source, Stage: h[3], Pinned: true, Orders: make(map[string][]History)}
	var rows [3]History
	for i, line := range lines[1 : len(lines)-1] {
		e, err := b.decode(line, i+2, []string{"client", "platform", "counter"}[i%3])
		if err != nil || e.Run != b.run || e.State != []string{"WORKING", "CANCELED"}[i/3] {
			return nil, invalidQt
		}
		if i != 0 && compare(rows[0].Working, e) != nil {
			return nil, invalidQt
		}
		if i < 3 {
			rows[i].Working = e
		} else {
			rows[i%3].Canceled = e
		}
	}
	if groups > 0 {
		if b.mirror.first.Line != 0 && b.mirror.first != rows[0].Working {
			return nil, invalidQt
		}
		b.mirror.first = rows[0].Working
		r.Orders[vendor] = rows[:]
	}
	b.mirror.blocked = h[3] == "BLOCKED"
	b.mirror.rank = rank
	return r, nil
}

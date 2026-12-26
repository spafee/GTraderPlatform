package main

import (
	"bufio"
	"errors"
	"io"
	"strings"
	"sync"
)

// Only one calculation and one control operation may be outstanding for a
// market. The cold settlement response can arrive after the later roll.
type process struct {
	mu      sync.Mutex
	input   io.WriteCloser
	pending map[string]chan string
	stopped bool
}

func (p *process) receive(out io.Reader) {
	s := bufio.NewScanner(out)
	for s.Scan() {
		line := s.Text()
		f := strings.Fields(line)
		if len(f) < 9 {
			break
		}
		key := strings.Join(f[1:5], " ")
		p.mu.Lock()
		waiting, ok := p.pending[key]
		if ok {
			delete(p.pending, key)
		}
		p.mu.Unlock()
		if !ok {
			break
		}
		waiting <- line
	}
	p.mu.Lock()
	defer p.mu.Unlock()
	p.stopped = true
	for _, c := range p.pending {
		close(c)
	}
	p.input.Close()
}

// Caller holds mu. Do not hold a market lock across the receipt wait.
func (p *process) exchange(key, line string) (string, error) {
	if p.stopped || p.pending[key] != nil || len(p.pending) >= 2 {
		p.mu.Unlock()
		return "", errors.New("market busy or unavailable")
	}
	ch := make(chan string, 1)
	p.pending[key] = ch
	_, err := io.WriteString(p.input, line+"\n")
	p.mu.Unlock()
	if err != nil {
		return "", err
	}
	result, ok := <-ch
	if !ok {
		return "", errors.New("offline owner stopped")
	}
	return result, nil
}

// Independent local simulator supervisor. There is no network or order input.
package main

import (
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"time"

	"gtrader/manager/internal/marketwire"
)

type bridge struct {
	root, source string
	markets      sync.Map
}

func compact(day string) string { return strings.ReplaceAll(day, "-", "") }
func syncDir(path string) error {
	d, err := os.Open(path)
	if err != nil {
		return err
	}
	defer d.Close()
	return d.Sync()
}
func writeReceipt(dir string, r marketwire.Receipt) error {
	f, err := os.OpenFile(filepath.Join(dir, "pending"), os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0600)
	if err != nil {
		return err
	}
	err = json.NewEncoder(f).Encode(r)
	if err == nil {
		err = f.Sync()
	}
	closeErr := f.Close()
	if err != nil || closeErr != nil {
		return errors.Join(err, closeErr)
	}
	if err = os.Rename(f.Name(), filepath.Join(dir, "result")); err != nil {
		return err
	}
	return syncDir(dir)
}
func (b *bridge) execute(q marketwire.Request) (r marketwire.Receipt, err error) {
	dir := filepath.Join(b.root, q.Nonce)
	if q.Lookup {
		raw, e := os.ReadFile(filepath.Join(dir, "result"))
		if e != nil {
			return r, e
		}
		if json.Unmarshal(raw, &r) != nil || r.Key != q.Key {
			return r, errors.New("unconfirmed receipt")
		}
		// A lookup can observe the rename before the writer finishes its
		// directory sync. Confirm the entry before reporting it as saved.
		return r, syncDir(dir)
	}
	// A durable claim precedes any pipe write. A missing receipt is never a
	// license to repeat the command, even following a manager or bridge crash.
	start := time.Now()
	if err = os.Mkdir(dir, 0700); err != nil {
		return r, err
	}
	if err = syncDir(b.root); err != nil {
		return r, err
	}
	claimed := time.Now()
	entry, _ := b.markets.LoadOrStore(q.Market, &process{})
	p := entry.(*process)
	p.mu.Lock()

	if p.input == nil {
		if err := b.start(p, q); err != nil {
			p.mu.Unlock()
			return r, err
		}
	}
	head := strings.Join([]string{q.Action, q.Market, compact(q.Day), q.Version}, " ")
	line := fmt.Sprintf("%s %s %s %s %s ", q.Action, q.Market, compact(q.Day), compact(q.Next), q.Version)
	if q.Action == "revise" {
		mode := "published"
		if q.Prepared {
			mode = "prepared"
		}
		line += fmt.Sprintf("%d %s %s", q.Previous, mode, marketwire.EncodeChain(q.Rows))
	} else {
		line += q.Current.Token() + " " + q.Following.Token()
		if q.Action == "publish" {
			line += " " + q.Expected
		}
	}
	reply, err := p.exchange(head, line)
	replied := time.Now()
	if err != nil {
		return r, err
	}
	f := strings.Fields(reply.line)
	if (len(f) != 9 && len(f) != 10) || f[1] != q.Action || f[2] != q.Market || f[3] != compact(q.Day) || f[4] != q.Version ||
		(f[0] != "ok" && f[0] != "error") || (f[0] == "ok") != (f[8] == "applied") {
		return r, errors.New("invalid offline response")
	}
	active, err := time.Parse("20060102", f[5])
	if err != nil {
		return r, err
	}
	r = marketwire.Receipt{Key: q.Key, ActiveDay: active.Format(time.DateOnly), Fills: f[6], Generation: f[7], Code: f[8], At: reply.at}
	decode := r.DecodeControl
	if q.Action == "revise" {
		decode = r.DecodeRevision
	}
	if r.Code == "applied" && (len(f) != 10 || !decode(f[9])) {
		return r, errors.New("unmatched rate versions or invalid balance")
	}
	err = writeReceipt(dir, r)
	// Keep slow bridge work visible even when the client stopped waiting.
	// The middle interval includes per-market locking and process startup.
	if end := time.Now(); err != nil || end.Sub(start) >= 4*time.Second {
		log.Printf("market bridge stream=%s step=%s claim_ms=%d exchange_ms=%d receipt_ms=%d stored=%t",
			q.Market, q.Action, claimed.Sub(start).Milliseconds(), replied.Sub(claimed).Milliseconds(), end.Sub(replied).Milliseconds(), err == nil)
	}
	return r, err
}
func (b *bridge) handle(c net.Conn, lane string) {
	defer c.Close()
	c.SetDeadline(time.Now().Add(10 * time.Second))
	var q marketwire.Request
	if json.NewDecoder(io.LimitReader(c, 6<<20)).Decode(&q) != nil || !q.Valid() {
		return
	}
	// Dedicated sockets reject a command from the other process, even a
	// receipt lookup. Keep an independent connection budget on each socket.
	if lane != "" && (lane == "settlement") != (q.Action == "settle") {
		return
	}
	if err := c.SetWriteDeadline(time.Now().Add(q.ResponseWindow() + 2*time.Second)); err != nil {
		return
	}
	r, err := b.execute(q)
	if err == nil {
		_ = json.NewEncoder(c).Encode(r)
	}
}
func main() {
	var b bridge
	split := flag.Bool("split", false, "separate settlement and owner control sockets")
	flag.StringVar(&b.root, "store", "", "absolute private directory")
	flag.StringVar(&b.source, "source", "", "absolute path to manager_market_source")
	flag.Parse()
	syscall.Umask(0077)
	info, err := os.Lstat(b.root)
	if err != nil || !filepath.IsAbs(b.root) || !filepath.IsAbs(b.source) || !info.IsDir() || info.Mode().Perm()&0077 != 0 || info.Sys().(*syscall.Stat_t).Uid != uint32(os.Getuid()) {
		log.Fatal("require private local store and absolute paths")
	}
	l, err := net.Listen("unix", filepath.Join(b.root, "market.sock"))
	if err != nil {
		log.Fatal(err)
	}
	defer l.Close()
	lane := ""
	if *split {
		calc, e := net.Listen("unix", filepath.Join(b.root, "settlement.sock"))
		if e != nil {
			log.Fatal(e)
		}
		defer calc.Close()
		go b.listen(calc, "settlement")
		lane = "control"
	}
	b.listen(l, lane)
}
func (b *bridge) listen(l net.Listener, lane string) {
	slots := make(chan struct{}, 32)
	for {
		c, e := l.Accept()
		if e != nil {
			log.Fatal(e)
		}
		select {
		case slots <- struct{}{}:
			go func() { defer func() { <-slots }(); b.handle(c, lane) }()
		default:
			c.Close()
		}
	}
}

func (b *bridge) start(p *process, q marketwire.Request) error {
	path := filepath.Join(b.root, "owner-"+q.Market)
	if _, e := os.Lstat(path); q.Action != "cutoff" || !os.IsNotExist(e) {
		return errors.New("offline owner unavailable")
	}
	cmd := exec.Command(b.source, path, q.Market, compact(q.Day), "--multiplex")
	cmd.Stderr = os.Stderr
	in, e := cmd.StdinPipe()
	if e != nil {
		return e
	}
	out, e := cmd.StdoutPipe()
	if e != nil {
		in.Close()
		return e
	}
	if e = cmd.Start(); e != nil {
		in.Close()
		out.Close()
		return e
	}
	p.input = in
	p.pending = make(map[string]chan pipeReply)

	go func() {
		p.receive(out)
		if cmd.Wait() != nil {
			log.Print("offline owner stopped")
		}
	}()
	return nil
}

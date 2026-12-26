// Independent local simulator supervisor. There is no network or order input.
package main

import (
	"bufio"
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
type process struct {
	mu     sync.Mutex
	input  io.WriteCloser
	output *bufio.Reader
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
		return r, nil
	}
	// A durable claim precedes any pipe write. A missing receipt is never a
	// license to repeat the command, even following a manager or bridge crash.
	if err = os.Mkdir(dir, 0700); err != nil {
		return r, err
	}
	if err = syncDir(b.root); err != nil {
		return r, err
	}
	entry, _ := b.markets.LoadOrStore(q.Market, &process{})
	p := entry.(*process)
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.input == nil {
		path := filepath.Join(b.root, "owner-"+q.Market)
		if _, e := os.Lstat(path); q.Action != "cutoff" || !os.IsNotExist(e) {
			return r, errors.New("offline owner unavailable")
		}
		cmd := exec.Command(b.source, path, q.Market, compact(q.Day))
		cmd.Stderr = os.Stderr
		in, e := cmd.StdinPipe()
		if e != nil {
			return r, e
		}
		out, e := cmd.StdoutPipe()
		if e != nil {
			in.Close()
			return r, e
		}
		if e = cmd.Start(); e != nil {
			in.Close()
			out.Close()
			return r, e
		}
		p.input, p.output = in, bufio.NewReaderSize(out, 4096)
		go func() {
			if cmd.Wait() != nil {
				log.Print("offline owner stopped")
			}
		}()
	}
	_, err = fmt.Fprintln(p.input, q.Action, q.Market, compact(q.Day), compact(q.Next), q.Version, q.Current.Token(), q.Following.Token())
	if err != nil {
		return r, err
	}
	line, err := p.output.ReadSlice('\n')
	if err != nil {
		return r, err
	}
	f := strings.Fields(string(line))
	if (len(f) != 9 && len(f) != 10) || f[1] != q.Action || f[2] != q.Market || f[3] != compact(q.Day) || f[4] != q.Version ||
		(f[0] != "ok" && f[0] != "error") || (f[0] == "ok") != (f[8] == "applied") {
		return r, errors.New("invalid offline response")
	}
	active, err := time.Parse("20060102", f[5])
	if err != nil {
		return r, err
	}
	r = marketwire.Receipt{Key: q.Key, ActiveDay: active.Format(time.DateOnly), Fills: f[6], Generation: f[7], Code: f[8], At: time.Now().UTC()}
	if r.Code == "applied" && (len(f) != 10 || !r.DecodeControl(f[9])) {
		return r, errors.New("unmatched rate versions or invalid balance")
	}
	return r, writeReceipt(dir, r)
}
func (b *bridge) handle(c net.Conn) {
	defer c.Close()
	c.SetDeadline(time.Now().Add(10 * time.Second))
	var q marketwire.Request
	if json.NewDecoder(io.LimitReader(c, 16384)).Decode(&q) != nil || !q.Valid() {
		return
	}
	r, err := b.execute(q)
	if err == nil {
		_ = json.NewEncoder(c).Encode(r)
	}
}
func main() {
	var b bridge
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
	slots := make(chan struct{}, 32)
	for {
		c, e := l.Accept()
		if e != nil {
			log.Fatal(e)
		}
		select {
		case slots <- struct{}{}:
			go func() { defer func() { <-slots }(); b.handle(c) }()
		default:
			c.Close()
		}
	}
}

// offline-bridge supervises private C++ simulations independently of the
// management service, and accepts commands on one local Unix socket only.
package main

import (
	"bufio"
	"context"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"syscall"
	"time"

	"google.golang.org/grpc"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/status"
	"gtrader/manager/bridge"
)

type segment struct {
	mu        sync.Mutex
	stdin     io.WriteCloser
	stdout    *bufio.Scanner
	child     *exec.Cmd
	attempted bool
	first     *bridge.Snapshot
}
type controller struct {
	bridge.UnimplementedOfflineServer
	mu           sync.Mutex
	root, source string
	active       map[string]*segment
}

var validDay = regexp.MustCompile(`^20[0-9][0-9]-[0-9][0-9]-[0-9][0-9]$`)

func unknown() error {
	return status.Error(codes.FailedPrecondition, "source unavailable or unresolved; no retry")
}
func (s *segment) close() {
	if s.child == nil {
		return
	}
	_ = s.stdin.Close()
	_ = s.child.Process.Kill()
	_ = s.child.Wait()
	s.child = nil
}
func (s *segment) read(day string) (*bridge.Snapshot, error) {
	// Bound subprocess I/O independently of the client deadline. A client
	// disconnect must not turn an unknown submission into a new submission.
	result := make(chan *bridge.Snapshot, 1)
	go func() {
		var packet bridge.Snapshot
		if !s.stdout.Scan() || json.Unmarshal(s.stdout.Bytes(), &packet) != nil || bridge.Check(&packet, day) != nil {
			result <- nil
			return
		}
		result <- &packet
	}()
	select {
	case packet := <-result:
		if packet != nil {
			return packet, nil
		}
	case <-time.After(18 * time.Second):
	}
	s.close()
	return nil, unknown()
}
func (b *controller) Capture(_ context.Context, in *bridge.Command) (*bridge.Snapshot, error) {
	if !validDay.MatchString(in.Day) || in.Cutoff != 0 || in.Generation != 0 {
		return nil, status.Error(codes.InvalidArgument, "invalid day")
	}
	if _, err := time.Parse(time.DateOnly, in.Day); err != nil {
		return nil, status.Error(codes.InvalidArgument, "invalid day")
	}
	b.mu.Lock()
	path := filepath.Join(b.root, in.Day)
	if _, err := os.Lstat(path); !os.IsNotExist(err) || b.active[in.Day] != nil || len(b.active) >= 8 {
		b.mu.Unlock()
		return nil, status.Error(codes.AlreadyExists, "retained or active day, or capacity limit")
	}
	s := &segment{}
	s.mu.Lock()
	defer s.mu.Unlock()
	b.active[in.Day] = s
	b.mu.Unlock()
	cmd := exec.Command(b.source, "--offline", path, strings.ReplaceAll(in.Day, "-", ""))
	cmd.Env = []string{"TZ=UTC", "LANG=C"}
	cmd.Stderr = os.Stderr
	stdin, err := cmd.StdinPipe()
	if err != nil {
		return nil, unknown()
	}
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		_ = stdin.Close()
		return nil, unknown()
	}
	if err = cmd.Start(); err != nil {
		return nil, unknown()
	}
	s.child, s.stdin, s.stdout = cmd, stdin, bufio.NewScanner(stdout)
	initial, err := s.read(in.Day)
	if err != nil || initial.State != "prepared" {
		s.close()
		return nil, unknown()
	}
	s.first = initial
	return initial, nil
}

func (b *controller) request(in *bridge.Command, op string) (*bridge.Snapshot, error) {
	b.mu.Lock()
	s := b.active[in.Day]
	b.mu.Unlock()
	if s == nil {
		return nil, unknown()
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.child == nil || s.first == nil {
		return nil, unknown()
	}
	if op != "observe" {
		if in.Cutoff != s.first.Cutoff || in.Generation != s.first.Generation {
			return nil, unknown()
		}
		if op == "submit" {
			if s.attempted {
				return nil, status.Error(codes.AlreadyExists, "submit_once already attempted")
			}
			s.attempted = true
		} else if !s.attempted {
			return nil, unknown()
		}
	}
	if _, err := fmt.Fprintln(s.stdin, op); err != nil {
		s.close()
		return nil, unknown()
	}
	return s.read(in.Day)
}
func (b *controller) Observe(_ context.Context, in *bridge.Command) (*bridge.Snapshot, error) {
	return b.request(in, "observe")
}
func (b *controller) SubmitOnce(_ context.Context, in *bridge.Command) (*bridge.Snapshot, error) {
	return b.request(in, "submit")
}
func (b *controller) Resolve(_ context.Context, in *bridge.Command) (*bridge.Snapshot, error) {
	return b.request(in, "resolve")
}

func main() {
	root := flag.String("store", "", "absolute private simulation directory")
	source := flag.String("source", "", "absolute path to manager_offline_source")
	flag.Parse()
	if !filepath.IsAbs(*root) || !filepath.IsAbs(*source) {
		log.Fatal("provide explicit --store and --source paths")
	}
	if err := os.MkdirAll(*root, 0700); err != nil {
		log.Fatal(err)
	}
	info, err := os.Lstat(*root)
	if err != nil || !info.IsDir() || info.Mode().Perm()&0077 != 0 {
		log.Fatal("simulation store must be a private directory")
	}
	info, err = os.Stat(*source)
	if err != nil || !info.Mode().IsRegular() || info.Mode().Perm()&0111 == 0 {
		log.Fatal("missing offline source executable")
	}
	listener, err := net.Listen("unix", filepath.Join(*root, "offline.sock"))
	if err != nil {
		log.Fatal(err)
	}
	defer listener.Close()
	srv := grpc.NewServer(grpc.MaxRecvMsgSize(4096), grpc.MaxConcurrentStreams(8))
	ctrl := &controller{root: *root, source: *source, active: map[string]*segment{}}
	bridge.RegisterOfflineServer(srv, ctrl)
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	go func() { <-ctx.Done(); srv.GracefulStop() }()
	log.Print("offline bridge ready")
	if err := srv.Serve(listener); err != nil {
		log.Print(err)
	}
	for _, s := range ctrl.active {
		s.close()
	}
}

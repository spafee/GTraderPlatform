//go:build linux

package main

import (
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"fmt"
	"io"
	"log"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"

	"gtrader/manager/internal/archivefeed"
)

type owner struct {
	pid                      string
	boot                     uint64
	key                      string
	primary, replica, output *os.File
}

func (o *owner) close() {
	for _, f := range []*os.File{o.primary, o.replica, o.output} {
		if f != nil {
			_ = f.Close()
		}
	}
}

func startKey(pid string, boot uint64) (string, error) {
	data, err := os.ReadFile("/proc/" + pid + "/stat")
	if err != nil {
		return "", err
	}
	parts := strings.Fields(string(data[bytes.LastIndexByte(data, ')')+1:]))
	if len(parts) < 20 || parts[0] == "Z" {
		return "", archivefeed.ErrInvalid
	}
	ticks, err := strconv.ParseUint(parts[19], 10, 64)
	if err != nil {
		return "", err
	}
	return fmt.Sprintf("%012d-%020d-%010s", boot, ticks, pid), nil
}

func pinned(path, fd string) (*os.File, error) {
	st, err := os.Lstat(path)
	if err != nil || !st.Mode().IsRegular() {
		return nil, archivefeed.ErrInvalid
	}
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	info, e := f.Stat()
	producer, e2 := os.Stat(fd)
	if e != nil || e2 != nil || !os.SameFile(st, info) || !os.SameFile(st, producer) {
		f.Close()
		return nil, archivefeed.ErrInvalid
	}
	return f, nil
}

// Inspect descriptors only for the configured executable, owned by our user.
// Never follow a directory just because its name or timestamps look recent.
func attach(pid string, boot uint64, exe os.FileInfo) (*owner, error) {
	key, err := startKey(pid, boot)
	if err != nil {
		return nil, err
	}
	proc := "/proc/" + pid
	args, err := os.ReadFile(proc + "/cmdline")
	if err != nil {
		return nil, err
	}
	fields := bytes.Split(args, []byte{0})
	if len(fields) < 3 {
		return nil, archivefeed.ErrInvalid
	}
	switch string(fields[1]) {
	case "--multi-capacity", "--soak-24h", "--peak-rollover", "--generation-recovery", "--lag-capacity":
	default:
		return nil, archivefeed.ErrInvalid
	}
	fdDir := proc + "/fd/"
	files, err := os.ReadDir(fdDir)
	if err != nil {
		return nil, err
	}
	links := map[string]string{}
	for _, entry := range files {
		fd := fdDir + entry.Name()
		link, e := os.Readlink(fd)
		if e == nil {
			links[link] = fd
		}
	}
	for path, fd := range links {
		if !strings.HasPrefix(path, "/tmp/gtrader-group-") || filepath.Base(path) != "daily" || filepath.Dir(filepath.Dir(path)) != "/tmp" {
			continue
		}
		mirror := path + "-replica"
		if links[mirror] == "" {
			continue
		}
		o := &owner{pid: pid, key: key, boot: boot}
		if o.primary, err = pinned(path, fd); err != nil {
			return nil, err
		}
		if o.replica, err = pinned(mirror, links[mirror]); err != nil {
			o.close()
			return nil, err
		}
		if logPath, e := os.Readlink(fdDir + "1"); e == nil {
			o.output, _ = pinned(logPath, fdDir+"1")
		}
		now, e := startKey(pid, boot)
		current, e2 := os.Stat(proc + "/exe")
		if e != nil || key != now || e2 != nil || !os.SameFile(current, exe) {
			o.close()
			return nil, archivefeed.ErrInvalid
		}
		return o, nil
	}
	return nil, archivefeed.ErrInvalid
}

// Keep the actual receiver file open before the producer removes the temporary
// directory. A matching committed file alone does not prove confirmation.
func (o *owner) capture(done <-chan struct{}, found chan<- *os.File) {
	root := filepath.Dir(o.primary.Name())
	ticker := time.NewTicker(20 * time.Millisecond)
	defer ticker.Stop()
	for {
		select {
		case <-done:
			found <- nil
			return
		case <-ticker.C:
			path := filepath.Join(root, "downstream", "committed")
			info, err := os.Lstat(path)
			if err != nil || !info.Mode().IsRegular() {
				continue
			}
			a, e := o.primary.Stat()
			b, e2 := os.Stat(o.primary.Name())
			dir, e3 := os.Lstat(filepath.Dir(path))
			if e != nil || e2 != nil || e3 != nil || !dir.IsDir() || !os.SameFile(a, b) {
				continue
			}
			f, err := pinned(path, path)
			if err == nil {
				found <- f
				return
			}
		}
	}
}

func confirmation(file *os.File, size int64) (uint64, uint64, error) {
	if file == nil {
		return 0, 0, archivefeed.ErrInvalid
	}
	st, err := file.Stat()
	if err != nil || st.Size() == 0 || st.Size() > 1<<20 {
		return 0, 0, archivefeed.ErrInvalid
	}
	data, err := io.ReadAll(io.NewSectionReader(file, 0, st.Size()))
	if err != nil {
		return 0, 0, err
	}
	var count, length, rows uint64
	var confirmations, verified, passed int
	for _, line := range strings.Split(string(data), "\n") {
		switch {
		case strings.HasPrefix(line, "downstream_confirmed_orders="):
			if n, _ := fmt.Sscanf(line, "downstream_confirmed_orders=%d downstream_bytes=%d", &count, &length); n != 2 {
				return 0, 0, archivefeed.ErrInvalid
			}
			confirmations++
		case strings.HasPrefix(line, "verified_rows="):
			if n, _ := fmt.Sscanf(line, "verified_rows=%d", &rows); n != 1 {
				return 0, 0, archivefeed.ErrInvalid
			}
			verified++
		case strings.HasPrefix(line, "functional=passed "):
			passed++
		}
	}
	if count == 0 || rows == 0 || length != uint64(size) || confirmations != 1 || verified != 1 || passed != 1 {
		return 0, 0, archivefeed.ErrInvalid
	}
	return count, rows, nil
}

func (o *owner) alive() bool { key, e := startKey(o.pid, o.boot); return e == nil && key == o.key }

func (o *owner) send(out io.Writer) error {
	done := make(chan struct{})
	found := make(chan *os.File, 1)
	go o.capture(done, found)
	_, err := io.WriteString(out, o.key)
	if err == nil {
		err = archivefeed.FollowPair(o.primary, o.replica, out, o.alive)
	}
	close(done)
	receipt := <-found
	if receipt != nil {
		defer receipt.Close()
	}
	if err != nil {
		return err
	}
	if receipt == nil {
		return archivefeed.ErrInvalid
	}
	st, err := receipt.Stat()
	if err != nil {
		return err
	}
	// Cleanup precedes the final buffered stdout write.
	for i := 0; i < 100 && o.alive(); i++ {
		time.Sleep(50 * time.Millisecond)
	}
	if o.alive() {
		return archivefeed.ErrInvalid
	}
	count, rows, err := confirmation(o.output, st.Size())
	if err != nil {
		return err
	}
	for _, n := range []uint64{uint64(st.Size()), count, rows} {
		if err = binary.Write(out, binary.BigEndian, n); err != nil {
			return err
		}
	}
	_, err = io.CopyN(out, receipt, st.Size())
	return err
}

func watch(path, digest string, send func(*owner) error) error {
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	defer f.Close()
	exe, err := f.Stat()
	if err != nil {
		return err
	}
	h := sha256.New()
	if _, err = io.Copy(h, f); err != nil || fmt.Sprintf("%x", h.Sum(nil)) != digest {
		return archivefeed.ErrInvalid
	}
	data, err := os.ReadFile("/proc/stat")
	if err != nil {
		return err
	}
	var boot uint64
	for _, line := range strings.Split(string(data), "\n") {
		if strings.HasPrefix(line, "btime ") {
			fmt.Sscanf(line, "btime %d", &boot)
		}
	}
	if boot == 0 {
		return archivefeed.ErrInvalid
	}
	seen := map[string]string{}
	for {
		entries, err := os.ReadDir("/proc")
		if err != nil {
			return err
		}
		active := map[string]string{}
		for _, entry := range entries {
			pid := entry.Name()
			if _, err = strconv.ParseUint(pid, 10, 32); err != nil {
				continue
			}
			st, e := entry.Info()
			if e != nil || st.Sys().(*syscall.Stat_t).Uid != uint32(os.Getuid()) {
				continue
			}
			running, e := os.Stat("/proc/" + pid + "/exe")
			if e != nil || !os.SameFile(exe, running) {
				continue
			}
			key, e := startKey(pid, boot)
			if e != nil {
				continue
			}
			if seen[pid] == key {
				active[pid] = key
				continue
			}
			o, e := attach(pid, boot, exe)
			if e != nil {
				continue
			}
			active[pid] = o.key
			go func() {
				defer o.close()
				log.Printf("bound %s", o.key)
				if err := send(o); err != nil {
					log.Printf("unverified %s: %v", o.key, err)
					return
				}
				log.Printf("verified %s", o.key)
			}()
		}
		seen = active
		time.Sleep(time.Second)
	}
}

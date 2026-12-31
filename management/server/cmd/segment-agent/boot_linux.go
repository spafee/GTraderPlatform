//go:build linux

package main

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"syscall"

	"gtrader/manager/internal/archivefeed"
)

// All spool directories for one host share a private parent. The kernel
// boot UUID is stable across wall-clock adjustments, unlike btime alone.
func bootKey(parent string) (uint64, error) {
	id, e := os.ReadFile("/proc/sys/kernel/random/boot_id")
	if e != nil {
		return 0, e
	}
	raw, e := os.ReadFile("/proc/stat")
	if e != nil {
		return 0, e
	}
	var seconds uint64
	for _, line := range strings.Split(string(raw), "\n") {
		if strings.HasPrefix(line, "btime ") {
			fmt.Sscanf(line, "btime %d", &seconds)
		}
	}
	return keepBoot(parent, strings.TrimSpace(string(id)), seconds)
}
func keepBoot(parent, id string, seconds uint64) (uint64, error) {
	if len(id) != 36 || seconds == 0 {
		return 0, archivefeed.ErrInvalid
	}
	lock, e := os.Open(parent)
	if e != nil {
		return 0, e
	}
	defer lock.Close()
	if e = syscall.Flock(int(lock.Fd()), syscall.LOCK_EX); e != nil {
		return 0, e
	}
	path := filepath.Join(parent, "boot.state")
	data, e := os.ReadFile(path)
	if e == nil {
		var old string
		var prior uint64
		if n, _ := fmt.Sscanf(string(data), "%s %d", &old, &prior); n != 2 || len(old) != 36 || prior == 0 {
			return 0, archivefeed.ErrInvalid
		}
		if old == id {
			return prior, nil
		}
		seconds = max(seconds, prior+1)
	} else if !os.IsNotExist(e) {
		return 0, e
	}
	f, e := os.CreateTemp(parent, ".boot-")
	if e != nil {
		return 0, e
	}
	defer os.Remove(f.Name())
	_, e = fmt.Fprintf(f, "%s %d\n", id, seconds)
	if e == nil {
		e = f.Sync()
	}
	if err := f.Close(); e == nil {
		e = err
	}
	if e != nil {
		return 0, e
	}
	if e = os.Rename(f.Name(), path); e != nil {
		return 0, e
	}
	return seconds, lock.Sync()
}

// Refuse new captures before archive growth can exhaust the shared volume.
func room(path string, budget int64) error {
	var st syscall.Statfs_t
	if e := syscall.Statfs(path, &st); e != nil {
		return e
	}
	if st.Bsize <= 0 || st.Bavail < st.Blocks/20 || (st.Bavail-st.Blocks/20) <= uint64(budget/st.Bsize) {
		return syscall.ENOSPC
	}
	return nil
}

//go:build linux

package main

import (
	"bytes"
	"errors"
	"io"
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"

	"gtrader/manager/internal/archivefeed"
)

// Reattach by comparing the pinned pair to the durable prefix, even when
// block boundaries differ. An existing byte is never silently replaced.
type mirror struct {
	file                 *os.File
	pos, existing, limit int64
}

func (m *mirror) Write(p []byte) (int, error) {
	n := len(p)
	if int64(n) > m.limit-m.pos {
		return 0, archivefeed.ErrInvalid
	}
	if m.pos < m.existing {
		overlap := min(int64(n), m.existing-m.pos)
		old := make([]byte, overlap)
		if _, err := m.file.ReadAt(old, m.pos); err != nil {
			return 0, err
		}
		if !bytes.Equal(old, p[:overlap]) {
			return 0, archivefeed.ErrInvalid
		}
		m.pos += overlap
		p = p[overlap:]
	}
	if len(p) > 0 {
		if _, err := m.file.WriteAt(p, m.pos); err != nil {
			return 0, err
		}
		if err := m.file.Sync(); err != nil {
			return 0, err
		}
		m.pos += int64(len(p))
	}
	return n, nil
}

func syncDirectory(path string) error {
	d, err := os.Open(path)
	if err != nil {
		return err
	}
	defer d.Close()
	return d.Sync()
}

func (o *owner) collect(root string, budget int64) (err error) {
	dir := filepath.Join(root, o.key)
	if err = os.Mkdir(dir, 0700); err != nil && !os.IsExist(err) {
		return err
	}
	if err = syncDirectory(root); err != nil {
		return err
	}
	if _, e := os.Stat(filepath.Join(dir, "seal.json")); e == nil {
		return nil
	} else if !os.IsNotExist(e) {
		return e
	}
	f, err := os.OpenFile(filepath.Join(dir, "observed"), os.O_CREATE|os.O_RDWR|syscall.O_NOFOLLOW, 0600)
	if err != nil {
		return err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return err
	}
	if err = room(dir, budget); err != nil {
		return err
	}
	if err = syncDirectory(dir); err != nil {
		return err
	}
	defer func() {
		if errors.Is(err, archivefeed.ErrInvalid) {
			if e := archivefeed.SaveSeal(dir, archivefeed.Seal{Failed: true}); e != nil {
				err = e
			}
		}
	}()
	done := make(chan struct{})
	found := make(chan *os.File, 1)
	go o.capture(done, found)
	m := mirror{file: f, existing: info.Size(), limit: budget}
	err = archivefeed.Mirror(o.primary, o.replica, &m, o.alive)
	close(done)
	receipt := <-found
	if receipt != nil {
		defer receipt.Close()
	}
	if err != nil {
		return err
	}
	if receipt == nil || m.pos < m.existing {
		return archivefeed.ErrInvalid
	}
	st, err := receipt.Stat()
	if err != nil {
		return err
	}
	if st.Size() <= 0 || st.Size() > min(256<<20, budget-m.pos) {
		return archivefeed.ErrInvalid
	}
	for i := 0; i < 100 && o.alive(); i++ {
		time.Sleep(50 * time.Millisecond)
	}
	if o.alive() {
		return archivefeed.ErrInvalid
	}
	count, rows, err := confirmation(o.output, st.Size())
	if err != nil || uint64(m.pos/archivefeed.Size) != rows {
		return archivefeed.ErrInvalid
	}
	seal := archivefeed.Seal{Rows: rows, Orders: count, Bytes: uint64(st.Size())}
	if err = archivefeed.PrepareSeal(dir, seal); err != nil {
		return err
	}
	r, err := os.OpenFile(filepath.Join(dir, "receipt.tmp"), os.O_CREATE|os.O_WRONLY|os.O_TRUNC|syscall.O_NOFOLLOW, 0600)
	if err != nil {
		return err
	}
	_, err = io.CopyN(r, receipt, st.Size())
	if err == nil {
		err = r.Sync()
	}
	if e := r.Close(); err == nil {
		err = e
	}
	if err != nil {
		return err
	}
	if err = os.Rename(r.Name(), filepath.Join(dir, "committed")); err != nil {
		return err
	}
	return archivefeed.SaveSeal(dir, seal)
}

// A killed watcher must never turn an incomplete batch into a settlement.
// A running owner is reattached by watch. Keep abandoned evidence on disk.
func abandon(dir string, current uint64) {
	if _, e := os.Stat(filepath.Join(dir, "seal.json")); !os.IsNotExist(e) {
		return
	}
	lock, e := os.Open(dir)
	if e != nil {
		return
	}
	defer lock.Close()
	if syscall.Flock(int(lock.Fd()), syscall.LOCK_EX|syscall.LOCK_NB) != nil {
		return
	}

	key := filepath.Base(dir)
	boot, _ := strconv.ParseUint(key[:12], 10, 64)
	pid := strings.TrimLeft(key[34:], "0")
	if current == boot {
		k, err := startKey(pid, boot)
		if k == key || err != nil && !os.IsNotExist(err) {
			return
		}
	}
	if _, e = os.Stat(filepath.Join(dir, "seal.json")); os.IsNotExist(e) {
		if err := archivefeed.RecoverSeal(dir); err != nil {
			log.Fatal(err)
		}
		log.Printf("recovered orphan %s", key)
	}
}

func deliver(root string, boot uint64, send func(string) error) {
	inFlight := map[string]bool{}
	type result struct {
		name   string
		failed bool
	}
	finished := make(chan result, 4)
	retry := map[string]time.Time{}

	for {
		entries, err := os.ReadDir(root)
		if err != nil {
			log.Fatal(err)
		}
		for i := len(entries) - 1; i >= 0; i-- {
			entry := entries[i]
			name := entry.Name()
			if !entry.IsDir() || !archivefeed.IsRun(name) {
				continue
			}
			path := filepath.Join(root, name)
			abandon(path, boot)
			if len(inFlight) >= 4 || inFlight[name] || time.Now().Before(retry[name]) {
				continue
			}
			if _, e := os.Stat(filepath.Join(path, "observed")); e != nil {
				continue
			}
			inFlight[name] = true
			go func() {
				outcome := result{name: name}
				defer func() { finished <- outcome }()
				if e := send(path); e != nil {
					if errors.Is(e, archivefeed.ErrFrozen) {
						if err := os.Rename(path, path+".frozen"); err != nil {
							log.Fatal(err)
						}
						if err := syncDirectory(root); err != nil {
							log.Fatal(err)
						}
						log.Printf("frozen %s", name)
						return
					}
					log.Printf("retain %s: %v", name, e)
					outcome.failed = true
					return
				}
				// A synced terminal acknowledgement permits removal of this private
				// transport copy only. Never delete owner files or receiver evidence.
				retired := path + ".acked"
				if err := os.Rename(path, retired); err != nil {
					log.Fatal(err)
				}
				if err := syncDirectory(root); err != nil {
					log.Fatal(err)
				}
				if err := os.RemoveAll(retired); err != nil {
					log.Print(err)
				}
				log.Printf("acknowledged %s", name)
			}()
		}

		select {
		case done := <-finished:
			delete(inFlight, done.name)
			if done.failed {
				retry[done.name] = time.Now().Add(3 * time.Second)
			} else {
				delete(retry, done.name)
			}
		case <-time.After(time.Second):
		}
	}
}

// The worker retains the already pinned descriptors through a supervisor
// restart, even during the producer's final unlink. The inherited directory
// lock prevents a replacement watcher from starting a second collector.
func (o *owner) launch(root string, budget int64) error {
	dir := filepath.Join(root, o.key)
	if e := os.Mkdir(dir, 0700); e != nil && !os.IsExist(e) {
		return e
	}
	lock, e := os.Open(dir)
	if e != nil {
		return e
	}
	defer lock.Close()
	if e = syscall.Flock(int(lock.Fd()), syscall.LOCK_EX); e != nil {
		return e
	}
	if !o.alive() {
		return nil
	}
	if _, e = os.Stat(filepath.Join(dir, "seal.json")); e == nil {
		return nil
	}
	if o.output == nil {
		return o.collect(root, budget)
	}
	cmd := exec.Command("/proc/self/exe", "capture", root, o.key, o.primary.Name(), strconv.FormatInt(budget, 10))
	cmd.ExtraFiles = []*os.File{o.primary, o.replica, o.output, lock}
	cmd.Stderr = os.Stderr
	if err := cmd.Run(); err != nil {
		if _, e := os.Stat(filepath.Join(dir, "seal.json")); e == nil {
			return archivefeed.ErrInvalid
		}
		return err
	}
	return nil
}

func captureWorker(args []string) error {
	if len(args) != 4 || !archivefeed.IsRun(args[1]) {
		return archivefeed.ErrInvalid
	}
	key := args[1]
	budget, e := strconv.ParseInt(args[3], 10, 64)
	if e != nil || budget <= 0 {
		return archivefeed.ErrInvalid
	}
	boot, _ := strconv.ParseUint(key[:12], 10, 64)
	o := owner{pid: strings.TrimLeft(key[34:], "0"), boot: boot, key: key, primary: os.NewFile(3, args[2]), replica: os.NewFile(4, args[2]+"-replica"), output: os.NewFile(5, "owner.log")}
	defer o.close()
	lock := os.NewFile(6, "run")
	if lock == nil || o.primary == nil || o.replica == nil || o.output == nil {
		return archivefeed.ErrInvalid
	}
	defer lock.Close()
	st, e := lock.Stat()
	dir, e2 := os.Stat(filepath.Join(args[0], key))
	if e != nil || e2 != nil || !os.SameFile(st, dir) || syscall.Flock(int(lock.Fd()), syscall.LOCK_EX|syscall.LOCK_NB) != nil {
		return archivefeed.ErrInvalid
	}
	return o.collect(args[0], budget)
}

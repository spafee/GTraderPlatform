package archivefeed

import (
	"bytes"
	"encoding/json"
	"errors"
	"io"
	"os"
	"path/filepath"
	"time"
)

const block = 256

func regular(path string) (*os.File, error) {
	st, err := os.Lstat(path)
	if err != nil || !st.Mode().IsRegular() {
		return nil, ErrInvalid
	}
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	info, err := f.Stat()
	if err != nil || !os.SameFile(st, info) {
		f.Close()
		return nil, ErrInvalid
	}
	return f, nil
}

// Follow holds both descriptors through the producer's final unlink. It never
// follows a replacement path, writes to the producer, or waits on its threads.
func Follow(dir string, out io.Writer) error {
	a, err := regular(filepath.Join(dir, "daily"))
	if err != nil {
		return err
	}
	defer a.Close()
	b, err := regular(filepath.Join(dir, "daily-replica"))
	if err != nil {
		return err
	}
	defer b.Close()
	return FollowPair(a, b, out, nil)
}

// FollowPair uses descriptors already bound to one owner, including after cleanup.
func FollowPair(a, b *os.File, out io.Writer, alive func() bool) error {
	return follow(a, b, out, alive, true)
}

// Mirror writes only common complete frames, independent of network progress.
func Mirror(a, b *os.File, out io.Writer, alive func() bool) error {
	return follow(a, b, out, alive, false)
}
func follow(a, b *os.File, out io.Writer, alive func() bool, framed bool) error {
	var offset int64
	x, y := make([]byte, block*Size), make([]byte, block*Size)
	for {
		left, err := a.Stat()
		if err != nil {
			return err
		}
		right, err := b.Stat()
		if err != nil {
			return err
		}
		if os.SameFile(left, right) || min(left.Size(), right.Size()) < offset {
			return ErrInvalid
		}
		size := min(int64(len(x)), (min(left.Size(), right.Size())-offset)/Size*Size)
		if size > 0 {
			if _, err = a.ReadAt(x[:size], offset); err != nil {
				return err
			}
			if _, err = b.ReadAt(y[:size], offset); err != nil {
				return err
			}
			if !bytes.Equal(x[:size], y[:size]) {
				return ErrInvalid
			}
			if framed {
				var length [4]byte
				be.PutUint32(length[:], uint32(size))
				if _, err = out.Write(length[:]); err != nil {
					return err
				}
			}
			if _, err = out.Write(x[:size]); err != nil {
				return err
			}
			offset += size
			continue
		}
		gone := 0
		for _, f := range []*os.File{a, b} {
			disk, err := os.Lstat(f.Name())
			if errors.Is(err, os.ErrNotExist) {
				gone++
				continue
			}
			info, e := f.Stat()
			if err != nil || e != nil || !os.SameFile(info, disk) {
				return ErrInvalid
			}
		}
		if gone == 2 {
			// Recheck after unlink in case the writer appended after Stat.
			l, err := a.Stat()
			if err != nil {
				return err
			}
			r, err := b.Stat()
			if err != nil {
				return err
			}
			if l.Size() != r.Size() || l.Size()%Size != 0 {
				return ErrInvalid
			}
			if offset == l.Size() {
				if !framed {
					return nil
				}
				_, err = out.Write([]byte{0, 0, 0, 0})
				return err
			}
			continue
		}
		if alive != nil && !alive() {
			// The owner may have unlinked both files between Lstat and exit.
			if _, e := os.Lstat(a.Name()); !os.IsNotExist(e) {
				return ErrInvalid
			}
			if _, e := os.Lstat(b.Name()); !os.IsNotExist(e) {
				return ErrInvalid
			}
			continue
		}
		time.Sleep(time.Second)
	}
}

type Status struct {
	Run      string    `json:"run"`
	Rows     int64     `json:"rows"`
	Orders   int64     `json:"orders"`
	Fills    int64     `json:"fills"`
	Updated  time.Time `json:"updated"`
	Identity Identity  `json:"-"`
	State    string    `json:"state"`
}

func publish(dir string, s Status) error {
	tmp, err := os.CreateTemp(dir, "cursor-")
	if err != nil {
		return err
	}
	defer os.Remove(tmp.Name())
	err = json.NewEncoder(tmp).Encode(s)
	if e := tmp.Close(); err == nil {
		err = e
	}
	if err != nil {
		return err
	}
	return os.Rename(tmp.Name(), filepath.Join(dir, "cursor.json"))
}

// Record is a cold consumer. The cursor advances only after an entire block
// passes validation and is synced. A disconnected stream is never a seal.
func Record(dir string, in io.Reader) error { return record(dir, in, true) }

func record(dir string, in io.Reader, requireEOF bool) (err error) {
	if err = os.Mkdir(dir, 0700); err != nil {
		return err
	}
	f, err := os.OpenFile(filepath.Join(dir, "observed"), os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
	if err != nil {
		return err
	}
	defer f.Close()
	s := Status{Run: filepath.Base(dir), State: "observing"}
	defer func() {
		s.State = "ended"
		if err != nil {
			s.State = "invalid"
		}
		if e := publish(dir, s); err == nil {
			err = e
		}
	}()

	var header, previous uint64
	buf := make([]byte, block*Size)
	for {
		var size [4]byte
		if _, err = io.ReadFull(in, size[:]); err != nil {
			return err
		}
		complete := int(be.Uint32(size[:]))
		if complete == 0 {
			if s.Rows == 0 || uint64(s.Rows) < (header+93)/94 {
				return ErrInvalid
			}
			if !requireEOF {
				return nil
			}
			if n, e := io.ReadFull(in, size[:1]); n != 0 || e != io.EOF {
				return ErrInvalid
			}
			return nil
		}
		if complete < 0 || complete > len(buf) || complete%Size != 0 {
			return ErrInvalid
		}
		pending := buf[:complete]
		if _, err = io.ReadFull(in, pending); err != nil {
			return err
		}
		next, e := advance(s, pending, &header, &previous)
		if e != nil {
			return e
		}
		if _, err = f.Write(pending[:complete]); err != nil {
			return err
		}
		if err = f.Sync(); err != nil {
			return err
		}
		next.Updated = time.Now().UTC()
		if err = publish(dir, next); err != nil {
			return err
		}
		s = next
	}
}

func advance(s Status, pending []byte, h, p *uint64) (Status, error) {
	header, previous := *h, *p
	next := s
	for i := 0; i < len(pending); i += Size {
		row := pending[i : i+Size]
		next.Rows++
		event, decodeErr := Decode(row, next.Rows, &next.Identity)
		if decodeErr != nil {
			return Status{}, decodeErr
		}
		if next.Rows == 1 {
			header = be.Uint64(row[194:])
			if header == 0 || header > 1<<32 {
				return Status{}, ErrInvalid
			}
		}
		if (uint64(next.Rows) <= ((header+93)/94)) != (be.Uint64(row[154:]) == 0) || be.Uint64(row[186:]) < previous {
			return Status{}, ErrInvalid
		}
		if be.Uint64(row[154:]) == 0 && be.Uint64(row[194:]) != header {
			return Status{}, ErrInvalid
		}
		previous = be.Uint64(row[186:])
		switch event.Kind {
		case "submit":
			next.Orders++
		case "fill":
			next.Fills++
		}
	}

	*h, *p = header, previous
	return next, nil
}

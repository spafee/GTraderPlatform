package archivefeed

import (
	"bytes"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"io"
	"net"
	"os"
	"path/filepath"
	"syscall"
	"time"
)

// One connection per run. Offset and SHA-256 of the entire retained prefix
// are compared before *either* file may grow. Only a synced terminal result
// receives an ACK. This protocol never submits or retries a business command.
const (
	heartbeat = uint32(0xffffffff)
	abort     = heartbeat - 1
)

type Link struct{ net.Conn }

func (l Link) Read(b []byte) (int, error) {
	if e := l.SetReadDeadline(time.Now().Add(60 * time.Second)); e != nil {
		return 0, e
	}
	return l.Conn.Read(b)
}
func (l Link) Write(b []byte) (int, error) {
	if e := l.SetWriteDeadline(time.Now().Add(60 * time.Second)); e != nil {
		return 0, e
	}
	return l.Conn.Write(b)
}

func prefix(f *os.File, n int64) ([]byte, error) {
	h := sha256.New()
	if _, err := io.CopyN(h, io.NewSectionReader(f, 0, n), n); err != nil {
		return nil, err
	}
	return h.Sum(be.AppendUint64(nil, uint64(n))), nil
}
func offset(c io.Reader, f *os.File, budget int64) (int64, error) {
	var reply [40]byte
	if _, err := io.ReadFull(c, reply[:]); err != nil {
		return 0, err
	}
	n := int64(be.Uint64(reply[:]))
	if n < 0 || n > budget {
		return 0, ErrInvalid
	}
	local, e := prefix(f, n)
	if e != nil || !bytes.Equal(reply[:], local) {
		return 0, ErrInvalid
	}
	return n, nil
}

type Seal struct {
	Rows, Orders, Bytes uint64
	Failed              bool
}

// PrepareSeal records the verified producer counts before copying the receipt.
// The public seal follows receipt fsync and rename.
func PrepareSeal(dir string, s Seal) error {
	data, e := json.Marshal(s)
	if e != nil {
		return e
	}
	return writeAtomic(dir, "prepared.json", data)
}
func RecoverSeal(dir string) error {
	raw, e := os.ReadFile(filepath.Join(dir, "prepared.json"))
	if e != nil && !os.IsNotExist(e) {
		return e
	}
	var s Seal
	if json.Unmarshal(raw, &s) == nil && !s.Failed && s.Bytes > 0 && s.Rows > 0 && s.Orders > 0 {
		for _, name := range []string{"committed", "receipt.tmp"} {
			f, err := regular(filepath.Join(dir, name))
			if err != nil {
				continue
			}
			st, err := f.Stat()
			if err == nil {
				err = f.Sync()
			}
			f.Close()
			if err != nil {
				return err
			}
			if uint64(st.Size()) != s.Bytes {
				continue
			}
			if name != "committed" {
				if err = os.Rename(f.Name(), filepath.Join(dir, "committed")); err != nil {
					return err
				}
			}
			return SaveSeal(dir, s)
		}
	}
	return SaveSeal(dir, Seal{Failed: true})
}
func SaveSeal(dir string, s Seal) error {
	data, e := json.Marshal(s)
	if e != nil {
		return e
	}
	return writeAtomic(dir, "seal.json", data)
}
func readSeal(dir string) (Seal, error) {
	var s Seal
	raw, e := os.ReadFile(filepath.Join(dir, "seal.json"))
	if e != nil {
		return s, e
	}
	e = json.Unmarshal(raw, &s)
	return s, e
}
func IsRun(name string) bool { return runName.MatchString(name) }

// Forward tails the source spool independently of the capture worker.
func Forward(dir string, c io.ReadWriter, budget int64) error {
	run := filepath.Base(dir)
	if !IsRun(run) {
		return ErrInvalid
	}
	f, e := regular(filepath.Join(dir, "observed"))
	if e != nil {
		return e
	}
	defer f.Close()
	if _, e = io.WriteString(c, "SG02"+run); e != nil {
		return e
	}
	pos, e := offset(c, f, budget)
	if e != nil {
		return e
	}
	if pos%Size != 0 {
		return ErrInvalid
	}
	var seal Seal
	for {
		seal, e = readSeal(dir)
		live := os.IsNotExist(e)
		if e != nil && !live {
			return e
		}
		st, e := f.Stat()
		if e != nil {
			return e
		}
		if st.Size() < pos || st.Size() > budget {
			return ErrInvalid
		}
		n := min(st.Size()/Size*Size-pos, int64(block*Size))
		if n > 0 {
			if _, e = c.Write(be.AppendUint32(nil, uint32(n))); e != nil {
				return e
			}
			if _, e = io.CopyN(c, io.NewSectionReader(f, pos, n), n); e != nil {
				return e
			}
			pos += n
			continue
		}
		if !live {
			break
		}
		if _, e = c.Write(be.AppendUint32(nil, heartbeat)); e != nil {
			return e
		}
		var pong [1]byte
		if _, e = io.ReadFull(c, pong[:]); e != nil {
			return e
		}
		if pong[0] != 2 {
			return ErrInvalid
		}
		time.Sleep(time.Second)
	}
	if seal.Failed {
		if _, e = c.Write(be.AppendUint32(nil, abort)); e != nil {
			return e
		}
	} else {
		r, e := regular(filepath.Join(dir, "committed"))
		if e != nil {
			return e
		}
		defer r.Close()
		st, e := r.Stat()
		if e != nil || seal.Bytes != uint64(st.Size()) || st.Size() > budget-pos || seal.Rows != uint64(pos/Size) {
			return ErrInvalid
		}
		end := make([]byte, 4)
		for _, v := range []uint64{seal.Bytes, seal.Orders, seal.Rows} {
			end = be.AppendUint64(end, v)
		}
		if _, e = c.Write(end); e != nil {
			return e
		}
		n, e := offset(c, r, st.Size())
		if e != nil {
			return e
		}
		if _, e = io.CopyN(c, io.NewSectionReader(r, n, st.Size()-n), st.Size()-n); e != nil {
			return e
		}
	}
	// Explicit finish also confirms a prefix that already spans both files.
	if _, e = c.Write([]byte{1}); e != nil {
		return e
	}
	var ack [1]byte
	if _, e = io.ReadFull(c, ack[:]); e != nil {
		return e
	}
	if ack[0] == 3 {
		return ErrFrozen
	}
	if ack[0] != 1 {
		return ErrInvalid
	}
	return nil
}

func appendFile(dir, name string) (*os.File, error) {
	f, e := os.OpenFile(filepath.Join(dir, name), os.O_RDWR|os.O_CREATE|syscall.O_NOFOLLOW, 0600)
	if e != nil {
		return nil, e
	}
	st, e := f.Stat()
	if e != nil || !st.Mode().IsRegular() {
		f.Close()
		return nil, ErrInvalid
	}
	return f, nil
}

func offer(c io.Writer, f *os.File, n int64) error {
	if e := f.Sync(); e != nil {
		return e
	}
	data, e := prefix(f, n)
	if e != nil {
		return e
	}
	_, e = c.Write(data)
	return e
}

var ErrFrozen = errors.New("unconfirmed evidence frozen")

func Accept(root string, c io.ReadWriter, budget int64) error {
	var hello [48]byte
	if _, e := io.ReadFull(c, hello[:]); e != nil {
		return e
	}
	run := string(hello[4:])
	if string(hello[:4]) != "SG02" || !IsRun(run) || budget < Size {
		return ErrInvalid
	}
	dir := filepath.Join(root, run)
	if e := os.Mkdir(dir, 0700); e != nil && !os.IsExist(e) {
		return e
	}
	if st, e := os.Lstat(dir); e != nil || !st.IsDir() {
		return ErrInvalid
	}
	lock, e := appendFile(dir, "receive.lock")
	if e != nil {
		return e
	}
	defer lock.Close()
	if e = syscall.Flock(int(lock.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); e != nil {
		return e
	}
	b := Batch{Run: run, State: "pending"}
	raw, e := os.ReadFile(filepath.Join(dir, "result.json"))
	terminal := e == nil
	if terminal {
		var ev evidence
		if json.Unmarshal(raw, &ev) != nil || ev.Result.Run != run || CheckEvidence(root, ev.Result) != nil {
			return ErrInvalid
		}
		b = ev.Result
	} else if !os.IsNotExist(e) {
		return e
	} else if e = publishRun(root, b, true); e != nil {
		return e
	}

	f, e := appendFile(dir, "observed")
	if e != nil {
		return e
	}
	defer f.Close()
	st, e := f.Stat()
	if e != nil || st.Size() > budget {
		return ErrInvalid
	}
	size := st.Size() / Size * Size
	if size != st.Size() {
		if terminal {
			return ErrInvalid
		}
		if e = f.Truncate(size); e != nil {
			return e
		}
	}
	s := Status{Run: run, State: "observing"}
	var header, previous uint64
	buf := make([]byte, block*Size)
	for remaining := size; remaining > 0; {
		p := buf[:min(remaining, int64(len(buf)))]
		if _, e = io.ReadFull(f, p); e != nil {
			return e
		}
		if s, e = advance(s, p, &header, &previous); e != nil {
			return e
		}
		remaining -= int64(len(p))
	}
	if e = offer(c, f, size); e != nil {
		return e
	}
	var frame [4]byte
	for {
		if _, e = io.ReadFull(c, frame[:]); e != nil {
			return e
		}
		n := be.Uint32(frame[:])
		if n == heartbeat {
			if _, e = c.Write([]byte{2}); e != nil {
				return e
			}
			continue
		}
		if n == abort || n == 0 {
			break
		}
		if terminal || n > uint32(len(buf)) || n%Size != 0 || int64(n) > budget-size {
			return ErrInvalid
		}
		p := buf[:n]
		if _, e = io.ReadFull(c, p); e != nil {
			return e
		}
		if s, e = advance(s, p, &header, &previous); e != nil {
			return e
		}
		if _, e = f.Write(p); e != nil {
			return e
		}
		if e = f.Sync(); e != nil {
			return e
		}
		size += int64(n)
		s.Updated = time.Now().UTC()
		if e = publish(dir, s); e != nil {
			return e
		}
	}
	failed := be.Uint32(frame[:]) == abort
	if terminal && failed && b.State != "frozen" {
		return ErrInvalid
	}
	if !failed {
		var trailer [24]byte
		if _, e = io.ReadFull(c, trailer[:]); e != nil {
			return e
		}
		length := int64(be.Uint64(trailer[:]))
		if length <= 0 || length > min(budget-size, 256<<20) || length%8 != 0 || uint64(s.Orders) != be.Uint64(trailer[8:]) || uint64(s.Rows) != be.Uint64(trailer[16:]) {
			return ErrInvalid
		}
		r, e := appendFile(dir, "committed")
		if e != nil {
			return e
		}
		defer r.Close()
		n, e := r.Seek(0, io.SeekEnd)
		if e != nil || n > length || terminal && n != length {
			return ErrInvalid
		}
		if e = offer(c, r, n); e != nil {
			return e
		}
		if _, e = io.CopyN(r, c, length-n); e != nil {
			return e
		}
		if e = r.Sync(); e != nil {
			return e
		}
	}
	var finish [1]byte
	if _, e = io.ReadFull(c, finish[:]); e != nil || finish[0] != 1 {
		return ErrInvalid
	}
	if !terminal {
		s.State = "ended"
		s.Updated = time.Now().UTC()
		data, _ := json.Marshal(s)
		if e = writeAtomic(dir, "cursor.json", data); e != nil {
			return e
		}
		b.State = "frozen"
		if !failed {
			result, err := Verify(dir)
			if err == nil {
				b.State = "verified"
				b.Settlement = result
			} else if !errors.Is(err, ErrInvalid) {
				return err
			}
		}
		if e = publishRun(root, b, true); e != nil {
			return e
		}
	} else {
		current, err := Current(root)
		if err != nil {
			return err
		}
		if current.Run == run && current.State == "pending" {
			if e = publishRun(root, b, true); e != nil {
				return e
			}
		}
	}
	// Even a late batch may be the only remaining copy after ACK.
	for _, path := range []string{dir, root} {
		d, err := os.Open(path)
		if err != nil {
			return err
		}
		err = d.Sync()
		d.Close()
		if err != nil {
			return err
		}
	}
	ack := byte(1)
	if b.State != "verified" {
		ack = 3
	}
	_, e = c.Write([]byte{ack})
	return e
}

package archivefeed

import (
	"bytes"
	"encoding/json"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"syscall"
	"time"
)

// A single atomically published pointer per trusted host. Only the receiver
// can write this tree. Do not use wall clock completion order to pick a run.
type Batch struct {
	Run        string      `json:"run"`
	State      string      `json:"state"`
	Updated    time.Time   `json:"updated"`
	Settlement *Settlement `json:"settlement,omitempty"`
}

var runName = regexp.MustCompile(`^[0-9]{12}-[0-9]{20}-[0-9]{10}$`)

const currentName = "active.json"

func Current(root string) (Batch, error) {
	var b Batch
	f, err := regular(filepath.Join(root, currentName))
	if err != nil {
		return b, err
	}
	defer f.Close()
	decoder := json.NewDecoder(f)
	decoder.DisallowUnknownFields()
	if err = decoder.Decode(&b); err != nil || decoder.Decode(new(any)) != io.EOF || !runName.MatchString(b.Run) || b.Updated.IsZero() {
		return Batch{}, ErrInvalid
	}
	switch b.State {
	case "pending", "frozen":
		if b.Settlement != nil {
			return Batch{}, ErrInvalid
		}
	case "verified":
		if b.Settlement == nil || b.Settlement.Rows <= 0 || b.Settlement.Accounts == nil || b.Settlement.Positions == nil {
			return Batch{}, ErrInvalid
		}
	default:
		return Batch{}, ErrInvalid
	}
	return b, nil
}

// Store the terminal result per run as well as the current view. A slow
// previous run may finish after its successor has already started.
type evidence struct {
	Result              Batch
	Observed, Committed [2]int64
}

func proof(root string, b Batch) ([]byte, error) {
	e := evidence{Result: b}
	if b.State == "verified" {
		for name, target := range map[string]*[2]int64{"observed": &e.Observed, "committed": &e.Committed} {
			st, err := os.Lstat(filepath.Join(root, b.Run, name))
			if err != nil || !st.Mode().IsRegular() || st.Size() <= 0 {
				return nil, ErrInvalid
			}
			*target = [2]int64{st.Size(), st.ModTime().UnixNano()}
		}
	}
	return json.Marshal(e)
}
func CheckEvidence(root string, b Batch) error {
	want, err := proof(root, b)
	if err != nil {
		return err
	}
	f, err := regular(filepath.Join(root, b.Run, "result.json"))
	if err != nil {
		return err
	}
	defer f.Close()
	got, err := io.ReadAll(io.LimitReader(f, int64(len(want)+1)))
	if err != nil || !bytes.Equal(got, want) {
		return ErrInvalid
	}
	return nil
}

func publishBatch(root string, b Batch) error { return publishRun(root, b, false) }
func publishRun(root string, b Batch, resume bool) error {
	lock, err := os.OpenFile(filepath.Join(root, "publish.lock"), os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return err
	}
	defer lock.Close()
	if err = syscall.Flock(int(lock.Fd()), syscall.LOCK_EX); err != nil {
		return err
	}
	if !runName.MatchString(b.Run) {
		return ErrInvalid
	}
	b.Updated = time.Now().UTC()
	if _, err = os.Lstat(filepath.Join(root, currentName)); err == nil {
		old, err := Current(root)
		if resume && err == nil && b.State == "pending" && b.Run <= old.Run && (b.Run < old.Run || old.State == "pending") {
			return nil
		}
		if err != nil || b.Run == old.Run && (old.State != "pending" || b.State == "pending") || b.Run > old.Run && b.State != "pending" || b.Run < old.Run && b.State == "pending" {
			return ErrInvalid
		}
		if b.State != "pending" {
			dir := filepath.Join(root, b.Run)
			if _, e := os.Lstat(filepath.Join(dir, "result.json")); resume && e == nil {
				// A crash between syncing the terminal evidence and changing active.json.
				var saved evidence
				data, e := os.ReadFile(filepath.Join(dir, "result.json"))
				if e != nil || json.Unmarshal(data, &saved) != nil || saved.Result.Run != b.Run || saved.Result.State != b.State || CheckEvidence(root, saved.Result) != nil {
					return ErrInvalid
				}
				b.Updated = saved.Result.Updated
				if CheckEvidence(root, b) != nil {
					return ErrInvalid
				}
			} else if !os.IsNotExist(e) {
				return ErrInvalid
			} else {
				data, e := proof(root, b)
				if e != nil {
					return e
				}
				if e = writeAtomic(dir, "result.json", data); e != nil {
					return e
				}
			}
			if b.Run < old.Run {
				return nil
			}
		}
	} else if !os.IsNotExist(err) || b.State != "pending" {
		return ErrInvalid
	}
	data, err := json.Marshal(b)
	if err != nil {
		return err
	}
	return writeAtomic(root, currentName, data)
}
func writeAtomic(root, name string, data []byte) error {
	f, err := os.CreateTemp(root, ".batch-")
	if err != nil {
		return err
	}
	defer os.Remove(f.Name())
	_, err = f.Write(data)
	if err == nil {
		err = f.Sync()
	}
	if closeErr := f.Close(); err == nil {
		err = closeErr
	}
	if err != nil {
		return err
	}
	if err = os.Rename(f.Name(), filepath.Join(root, name)); err != nil {
		return err
	}
	d, err := os.Open(root)
	if err != nil {
		return err
	}
	defer d.Close()
	return d.Sync()
}

// Receive accepts a stream from one authenticated collector. A zero block
// ends the paired GOA1 stream. The following bytes are sent only after the
// producer's independent consumer lookup reports confirmation.
func Receive(root string, in io.Reader, budget int64) (err error) {
	var key [44]byte
	if _, err = io.ReadFull(in, key[:]); err != nil {
		return err
	}
	run := string(key[:])
	if !runName.MatchString(run) || budget < Size {
		return ErrInvalid
	}
	b := Batch{Run: run, State: "pending"}
	if err = publishBatch(root, b); err != nil {
		return err
	}
	defer func() {
		if err != nil {
			_ = publishBatch(root, Batch{Run: run, State: "frozen"})
		}
	}()
	dir := filepath.Join(root, run)
	limited := &io.LimitedReader{R: in, N: budget}
	if err = record(dir, limited, false); err != nil {
		return fmt.Errorf("capture: %w", err)
	}
	var trailer [24]byte
	if _, err = io.ReadFull(limited, trailer[:]); err != nil {
		return err
	}
	length := be.Uint64(trailer[:])
	if length == 0 || length > uint64(limited.N) || length%8 != 0 {
		return ErrInvalid
	}
	f, err := os.OpenFile(filepath.Join(dir, "committed"), os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0600)
	if err != nil {
		return err
	}
	_, err = io.CopyN(f, limited, int64(length))
	if err == nil {
		err = f.Sync()
	}
	if e := f.Close(); err == nil {
		err = e
	}
	if err != nil {
		return err
	}
	if n, e := io.ReadFull(in, make([]byte, 1)); n != 0 || e != io.EOF {
		return ErrInvalid
	}
	settlement, err := Verify(dir)
	if err != nil {
		return fmt.Errorf("reconcile: %w", err)
	}
	if uint64(settlement.Orders) != be.Uint64(trailer[8:]) || uint64(settlement.Rows) != be.Uint64(trailer[16:]) {
		return ErrInvalid
	}
	b.State = "verified"
	b.Settlement = settlement
	return publishBatch(root, b)
}

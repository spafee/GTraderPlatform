package archivefeed

import (
	"encoding/json"
	"io"
	"os"
	"path/filepath"
	"sync"
	"time"
)

// Source pins one append-only mirror. Replacing a batch requires an explicit
// rebind. A client can select a configured label but cannot supply paths.
type Source struct {
	dir  string
	file os.FileInfo
	mu   sync.Mutex
	last Status
}

func Open(dir string) (*Source, error) {
	if !filepath.IsAbs(dir) || filepath.Clean(dir) != dir {
		return nil, ErrInvalid
	}
	real, err := filepath.EvalSymlinks(dir)
	if err != nil || real != dir {
		return nil, ErrInvalid
	}
	f, err := regular(filepath.Join(dir, "observed"))
	if err != nil {
		return nil, err
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil {
		return nil, err
	}
	source := &Source{dir: dir, file: st}
	if _, err = source.Read(0); err != nil {
		return nil, err
	}
	return source, nil
}

type Page struct {
	Status
	Next  int64   `json:"next"`
	Items []Event `json:"items"`
}

func (s *Source) Read(before int64) (Page, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	// A publication may atomically replace the cursor between Lstat and Open.
	// Never retry a change to the pinned observations file.
	var cursor *os.File
	var err error
	for range 3 {
		cursor, err = regular(filepath.Join(s.dir, "cursor.json"))
		if err == nil {
			break
		}
	}
	if err != nil {
		return Page{}, err
	}
	defer cursor.Close()
	raw, err := io.ReadAll(io.LimitReader(cursor, 4097))
	st := Status{Orders: -1, Fills: -1}
	if err != nil || len(raw) > 4096 || json.Unmarshal(raw, &st) != nil || st.Run != filepath.Base(s.dir) || st.Rows < 1 || st.Rows < s.last.Rows ||
		st.Orders < s.last.Orders || st.Fills < s.last.Fills || st.Orders > st.Rows-st.Fills || st.Updated.IsZero() || st.Updated.After(time.Now().Add(time.Second)) || st.Updated.Before(s.last.Updated) ||
		(st.State != "observing" && st.State != "ended") || (s.last.State == "ended" && (st.State != "ended" || st.Rows != s.last.Rows)) ||
		(st.Rows == s.last.Rows && (st.Orders != s.last.Orders || st.Fills != s.last.Fills)) {
		return Page{}, ErrInvalid
	}
	f, err := regular(filepath.Join(s.dir, "observed"))
	if err != nil {
		return Page{}, err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil || !os.SameFile(s.file, info) || info.Size()/Size < st.Rows || before < 0 || before > st.Rows {
		return Page{}, ErrInvalid
	}
	if before == 0 {
		before = st.Rows
	}
	first := max(int64(1), before-511)
	buf := make([]byte, (before-first+1)*Size)
	if _, err = f.ReadAt(buf, (first-1)*Size); err != nil {
		return Page{}, err
	}
	st.Identity = s.last.Identity
	page := Page{Items: []Event{}}
	for n := before; n >= first; n-- {
		offset := (n - first) * Size
		event, err := Decode(buf[offset:offset+Size], n, &st.Identity)
		if err != nil {
			return Page{}, err
		}
		page.Next = n - 1
		if event.Kind != "" {
			page.Items = append(page.Items, event)
		}
		if len(page.Items) == 50 {
			break
		}
	}
	s.last = st
	page.Status = st
	if st.State == "observing" && time.Since(st.Updated) > 30*time.Second {
		page.State = "stale"
	}
	return page, nil
}

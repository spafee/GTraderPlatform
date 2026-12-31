package archivefeed

import (
	"bytes"
	"hash/crc32"
	"os"
	"path/filepath"
	"testing"
)

// Minimal binary protocol vectors, never linked into the collector or API.
func vector(n uint64) []byte {
	b := make([]byte, Size)
	copy(b, "GOA1")
	be.PutUint32(b[4:], Size)
	be.PutUint16(b[8:], 1)
	words := []uint64{1, 99, 7, 11, 0x4d424731, 1, 1, 11, 7, 11, 0, 0, n, 1, 99, 7, n, 0, 0, 1, n, 0, 0}
	p := make([]uint64, 96)
	p[0] = 1
	if n > 1 {
		words[17], words[18], words[21], words[22] = 1, 3, n, n
		p[0], p[2], p[48] = 3, n, 5
		p[61], p[64], p[65], p[66], p[70], p[71], p[73], p[74] = 1, 1, 10, n, 99, 1, 1, 100
		for _, i := range []int{2, 3, 7, 8, 9, 12, 15, 16, 18, 21} {
			p[60+i] = 1
		}
		if n%2 == 1 {
			p[77] = 2
			words[18], p[0], p[48] = 5, 5, 7
			copy(p[5:28], p[60:83])
			clear(p[60:83])
			p[6], p[11], p[24], p[26], p[27] = 3, n-1, n, 1, 99
		}
	}
	for i, w := range append(words, p...) {
		be.PutUint64(b[10+8*i:], w)
	}
	be.PutUint32(b[Size-8:], crc32.ChecksumIEEE(b[:Size-8]))
	copy(b[Size-4:], "COMT")
	return b
}
func packet(rows ...[]byte) []byte {
	var b bytes.Buffer
	for _, row := range rows {
		_ = beWrite(&b, uint32(len(row)))
		b.Write(row)
	}
	return append(b.Bytes(), 0, 0, 0, 0)
}
func beWrite(b *bytes.Buffer, n uint32) error {
	var buf [4]byte
	be.PutUint32(buf[:], n)
	_, err := b.Write(buf[:])
	return err
}
func dir(t *testing.T) string {
	t.Helper()
	root, err := filepath.EvalSymlinks(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	return filepath.Join(root, "run")
}
func TestPages(t *testing.T) {
	path := dir(t)
	var frames []byte
	for i := uint64(1); i <= 103; i++ {
		frames = append(frames, vector(i)...)
	}
	if err := Record(path, bytes.NewReader(packet(frames))); err != nil {
		t.Fatal(err)
	}
	s, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	page, err := s.Read(0)
	if err != nil || page.Rows != 103 || page.Orders != 51 || page.Fills != 51 || page.State != "ended" || len(page.Items) != 50 || page.Items[0].Ticks != "99" || page.Items[1].Order != "102" || page.Next != 53 {
		t.Fatal(page, err)
	}
	older, err := s.Read(page.Next)
	if err != nil || older.Items[0].Ordinal != 53 || older.Next != 3 {
		t.Fatal(older, err)
	}
	if _, err = s.Read(104); err == nil {
		t.Fatal("accepted future cursor")
	}
	p := filepath.Join(path, "observed")
	if err = os.Rename(p, p+".old"); err != nil {
		t.Fatal(err)
	}
	if err = os.WriteFile(p, frames, 0600); err != nil {
		t.Fatal(err)
	}
	if _, err = s.Read(0); err == nil {
		t.Fatal("followed a different inode")
	}
	if err = Record(path, bytes.NewReader(packet(frames))); err == nil {
		t.Fatal("overwrote existing run")
	}
}
func TestRefusePartialAndCorrupt(t *testing.T) {
	bad := vector(2)
	bad[200] ^= 1
	good := packet(vector(1), vector(2))
	for i, data := range [][]byte{good[:len(good)-1], good[:len(good)-20], packet(vector(1), bad), packet(vector(1), vector(3)), packet(vector(1), vector(1)), append(good, 1)} {
		path := dir(t)
		if err := Record(path, bytes.NewReader(data)); err == nil {
			t.Fatal(i)
		}
		if _, err := Open(path); err == nil {
			t.Fatal("served damaged stream", i)
		}
	}
}
func TestFollowDivergence(t *testing.T) {
	path := t.TempDir()
	for name, n := range map[string]uint64{"daily": 1, "daily-replica": 2} {
		if err := os.WriteFile(filepath.Join(path, name), vector(n), 0600); err != nil {
			t.Fatal(err)
		}
	}
	var out bytes.Buffer
	if err := Follow(path, &out); err == nil || out.Len() != 0 {
		t.Fatal("divergent files accepted")
	}
}

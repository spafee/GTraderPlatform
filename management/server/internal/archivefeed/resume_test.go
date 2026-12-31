package archivefeed

import (
	"bytes"
	"io"
	"net"
	"os"
	"path/filepath"
	"testing"
	"time"
)

type cutLink struct {
	net.Conn
	left int
}

func (c *cutLink) Write(p []byte) (int, error) {
	if c.left < 0 {
		return c.Conn.Write(p)
	}
	if len(p) > c.left {
		n, _ := c.Conn.Write(p[:c.left])
		c.Close()
		return n, io.ErrUnexpectedEOF
	}
	c.left -= len(p)
	return c.Conn.Write(p)
}
func exchange(t *testing.T, root, src string, cut, ack int) (error, error) {
	t.Helper()
	a, b := net.Pipe()
	a.SetDeadline(time.Now().Add(10 * time.Second))
	b.SetDeadline(time.Now().Add(10 * time.Second))
	done := make(chan error, 1)
	go func() { defer b.Close(); done <- Accept(root, &cutLink{b, ack}, 1<<20) }()
	e := Forward(src, &cutLink{a, cut}, 1<<20)
	a.Close()
	return e, <-done
}
func TestResumeCut(t *testing.T) {
	const key = "001782911261-00000000001577425469-0004167988"
	root := filepath.Dir(dir(t))
	d, r := receiptVector(t)
	src := filepath.Join(filepath.Dir(d), key)
	if e := os.Rename(d, src); e != nil {
		t.Fatal(e)
	}
	if e := os.WriteFile(filepath.Join(src, "committed"), r, 0600); e != nil {
		t.Fatal(e)
	}
	if e := SaveSeal(src, Seal{Rows: 4, Orders: 1, Bytes: uint64(len(r))}); e != nil {
		t.Fatal(e)
	}
	for _, limit := range []int{48 + 4 + Size, 48 + 4 + 4*Size + 28 + 13} {
		if a, b := exchange(t, root, src, limit, -1); a == nil || b == nil {
			t.Fatal(a, b)
		}
		if current, e := Current(root); e != nil || current.State != "pending" || current.Settlement != nil {
			t.Fatal(current, e)
		}
	}
	// The response to the final receipt is lost after publication.
	if a, _ := exchange(t, root, src, -1, 80); a == nil {
		t.Fatal("false ACK")
	}
	before, e := Current(root)
	if e != nil || before.State != "verified" {
		t.Fatal(before, e)
	}
	// Only the hello, trailer and finish fit, no duplicate payload.
	if a, b := exchange(t, root, src, 48+28+1, -1); a != nil || b != nil {
		t.Fatal(a, b)
	}
	after, e := Current(root)
	if e != nil || before.Updated != after.Updated || CheckEvidence(root, after) != nil {
		t.Fatal(after, e)
	}
	for _, name := range []string{"observed", "committed"} {
		original, e := os.ReadFile(filepath.Join(src, name))
		if e != nil {
			t.Fatal(e)
		}
		copy, e := os.ReadFile(filepath.Join(root, key, name))
		if e != nil || !bytes.Equal(original, copy) {
			t.Fatal(name, e)
		}
		original[0] ^= 1
		if e = os.WriteFile(filepath.Join(src, name), original, 0600); e != nil {
			t.Fatal(e)
		}
		if a, _ := exchange(t, root, src, -1, -1); a == nil {
			t.Fatal("accepted divergent prefix", name)
		}
		original[0] ^= 1
		if e = os.WriteFile(filepath.Join(src, name), original, 0600); e != nil {
			t.Fatal(e)
		}
	}
}

func TestLateAndAbandoned(t *testing.T) {
	root := filepath.Dir(dir(t))
	const old = "001782911261-00000000001577425469-0004167988"
	const next = "001782911261-00000000001577425470-0004167989"
	if e := publishBatch(root, Batch{Run: next, State: "pending"}); e != nil {
		t.Fatal(e)
	}
	d, _ := receiptVector(t)
	src := filepath.Join(filepath.Dir(d), old)
	if e := os.Rename(d, src); e != nil {
		t.Fatal(e)
	}
	if e := SaveSeal(src, Seal{Failed: true}); e != nil {
		t.Fatal(e)
	}
	if a, b := exchange(t, root, src, -1, -1); a != ErrFrozen || b != nil {
		t.Fatal(a, b)
	}
	if b, e := Current(root); e != nil || b.Run != next || b.Settlement != nil {
		t.Fatal(b, e)
	}
	if data, e := os.ReadFile(filepath.Join(root, old, "result.json")); e != nil || !bytes.Contains(data, []byte("frozen")) {
		t.Fatal(e)
	}
}

func TestRecoverInterruptedReceipt(t *testing.T) {
	for _, n := range []int{5, 10} {
		d := t.TempDir()
		if e := PrepareSeal(d, Seal{Rows: 4, Orders: 1, Bytes: 10}); e != nil {
			t.Fatal(e)
		}
		if e := os.WriteFile(filepath.Join(d, "receipt.tmp"), make([]byte, n), 0600); e != nil {
			t.Fatal(e)
		}
		if e := RecoverSeal(d); e != nil {
			t.Fatal(e)
		}
		if s, e := readSeal(d); e != nil || s.Failed != (n < 10) {
			t.Fatal(s, e)
		}
	}
}

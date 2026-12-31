//go:build linux

package main

import (
	"os"
	"path/filepath"
	"testing"
)

func TestResumeMirror(t *testing.T) {
	path := filepath.Join(t.TempDir(), "observed")
	f, e := os.Create(path)
	if e != nil {
		t.Fatal(e)
	}
	defer f.Close()
	if _, e = f.WriteString("abcdef"); e != nil {
		t.Fatal(e)
	}
	m := mirror{file: f, existing: 6, limit: 9}
	if _, e = m.Write([]byte("abc")); e != nil {
		t.Fatal(e)
	}
	if _, e = m.Write([]byte("defghi")); e != nil {
		t.Fatal(e)
	}
	if _, e = m.Write([]byte("j")); e == nil {
		t.Fatal("budget")
	}
	m.pos = 0
	if _, e = m.Write([]byte("bbc")); e == nil {
		t.Fatal("accepted conflicting prefix")
	}
	if data, e := os.ReadFile(path); e != nil || string(data) != "abcdefghi" {
		t.Fatal(string(data), e)
	}
}

func TestBootKey(t *testing.T) {
	d := t.TempDir()
	for _, r := range []struct {
		id         string
		wall, want uint64
	}{
		{"aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa", 50, 50},
		{"aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa", 55, 50},
		{"bbbbbbbb-bbbb-bbbb-bbbb-bbbbbbbbbbbb", 45, 51},
	} {
		if n, e := keepBoot(d, r.id, r.wall); e != nil || n != r.want {
			t.Fatal(n, e)
		}
	}
}

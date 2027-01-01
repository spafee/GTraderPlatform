package uatorders

import (
	"net"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestQtMirror(t *testing.T) {
	dir, err := os.MkdirTemp("", "qt-")
	if err != nil {
		t.Fatal(err)
	}
	defer os.RemoveAll(dir)
	ln, err := net.Listen("unix", filepath.Join(dir, "orders.sock"))
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	batch, err := NewBatch(dir, "desk", "qt", "TAP")
	if err != nil {
		t.Fatal(err)
	}
	read := func(frame string, want bool) *Report {
		t.Helper()
		go func() {
			c, err := ln.Accept()
			if err == nil {
				defer c.Close()
				_, _ = c.Write([]byte(frame))
			}
		}()
		report, err := batch.Read()
		if (err == nil) != want || (report != nil) != want {
			t.Fatalf("unexpected mirror result %v %v", report, err)
		}
		return report
	}
	header := "UAT1\tdesk\tTAP\t"
	events := func(state string) string {
		var s string
		for _, src := range []string{"client", "platform", "counter"} {
			s += src + "\tdesk\tTAP\t20241128\tES2412\t000042\tT042\tBUY\t100\t1\t" + state + "\t0\n"
		}
		return s
	}
	w, c := events("WORKING"), events("CANCELED")
	active, done := header+"WORKING\n"+w, header+"CANCELED\n"+w+c
	if len(read(header+"WAITING\n", true).Orders) != 0 {
		t.Fatal("phantom order")
	}
	read(header+"INSERTING\n", true)
	for _, bad := range []string{active[:len(active)-1], done + w, active + c, strings.Replace(active, "TAP", "CTP", 1), strings.Replace(active, "desk", "other", 1), strings.Replace(active, "T042", "T041", 1), strings.Replace(active, "platform", "counter", 1), strings.ReplaceAll(active, "WORKING", "CANCELED"), strings.Replace(active, "100", "99", 1), strings.Repeat("x", 2049)} {
		read(bad, false)
	}
	if h := read(active, true).Orders["TAP"]; len(h) != 3 || h[2].Canceled.Line != 0 {
		t.Fatal("working is not final")
	}
	read(strings.ReplaceAll(done, "T042", "T043"), false)
	read(header+"CANCELING\n"+w, true)
	read(active, false)
	if r := read(done, true); r.Stage != "CANCELED" || r.Orders["TAP"][2].Canceled.Line != 7 {
		t.Fatal("missing terminal")
	}
	read(done, true)
	read(header+"WAITING\n", false)
	ln.Close()
	if r, err := batch.Read(); r != nil || err == nil {
		t.Fatal("disconnected reader returned stale rows")
	}
}

func TestQtStarting(t *testing.T) {
	for _, stage := range []string{"WAITING", "BLOCKED"} {
		b, err := NewBatch(t.TempDir(), "boot", "qt", "TAP")
		if err != nil {
			t.Fatal(err)
		}
		const prefix = "UAT1\tboot\tTAP\t"
		const start = prefix + "STARTING\n"
		for _, bad := range []string{start + "client\n", prefix + "STARTING", "UAT1SIM\tboot\tTAP\tSTARTING\n"} {
			if _, err := b.parseQt(bad); err == nil {
				t.Fatal("invalid startup frame")
			}
		}
		for _, want := range []string{"STARTING", "STARTING", stage} {
			r, err := b.parseQt(prefix + want + "\n")
			if err != nil || r.Stage != want || len(r.Orders) != 0 || r.Source != "qt" {
				t.Fatal(want, r, err)
			}
		}
		if _, err := b.parseQt(start); err == nil {
			t.Fatal("startup after", stage)
		}
	}
}

func TestMissingQuoteState(t *testing.T) {
	b, err := NewBatch(t.TempDir(), "blocked", "qt", "TAP")
	if err != nil {
		t.Fatal(err)
	}
	prefix := "UAT1\tblocked\tTAP\t"
	if r, err := b.parseQt(prefix + "BLOCKED\n"); err != nil || r.Stage != "BLOCKED" || len(r.Orders) != 0 {
		t.Fatal("missing trading state must block without order")
	}
	for _, state := range []string{"WAITING", "INSERTING", "CANCELED"} {
		if _, err := b.parseQt(prefix + state + "\n"); err == nil {
			t.Fatal("blocked session changed state")
		}
	}
}

func TestSimulatorMirrors(t *testing.T) {
	for _, tc := range []struct{ source, version string }{
		{"qt-simulator", "UAT1SIM"}, {"qt-replay", "UAT1REPLAY"},
	} {
		for _, vendor := range []string{"CTP", "TAP"} {
			t.Run(tc.source+vendor, func(t *testing.T) {
				b, err := NewBatch(t.TempDir(), "desk", tc.source, vendor)
				if err != nil {
					t.Fatal(err)
				}
				header := tc.version + "\tdesk\t" + vendor + "\t"
				frame := func(state string) string {
					var rows string
					for _, src := range []string{"client", "platform", "counter"} {
						rows += src + "\tdesk\t" + vendor + "\t20261231\tGC2701\t000000000042\t      A123456\tBUY\t21000\t1\t" + state + "\t0\n"
					}
					return rows
				}
				w, c := frame("WORKING"), frame("CANCELED")
				active, done := header+"WORKING\n"+w, header+"CANCELED\n"+w+c
				reject := func(s string) {
					t.Helper()
					if r, e := b.parseQt(s); e == nil || r != nil {
						t.Fatal("accepted invalid mirror")
					}
				}
				reject(header + "STARTING\n")
				if tc.source == "qt-replay" {
					reject(header + "BLOCKED\n")
					reject(header + "INSERTING\n")
					reject(header + "CANCELING\n" + w)
				}
				for _, v := range []string{"UAT1", "UAT1SIM", "UAT1REPLAY"} {
					if v != tc.version {
						reject(strings.Replace(active, tc.version, v, 1))
					}
				}
				for _, bad := range []string{strings.Replace(active, "A123456", "A123457", 1), strings.Replace(active, "      A", "     A", 1), strings.ReplaceAll(active, "000000000042", "0000000000042"), strings.ReplaceAll(active, "\t0\n", "\t1\n")} {
					reject(bad)
				}
				if r, e := b.parseQt(active); e != nil || r.Source != tc.source || r.Orders[vendor][0].Working.Sys != "      A123456" {
					t.Fatal(r, e)
				}
				reject(strings.ReplaceAll(done, "A123456", "A123457"))
				if r, e := b.parseQt(done); e != nil || r.Orders[vendor][2].Canceled.State != "CANCELED" {
					t.Fatal(r, e)
				}
				reject(active)
			})
		}
	}
}

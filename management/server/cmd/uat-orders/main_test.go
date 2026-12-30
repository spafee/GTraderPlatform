package main

import (
	"bytes"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

const header = "source\trun\tvendor\tday\tsymbol\tref\tsys\tside\tprice_ticks\tlots\tstate\tfilled\n"

// Two independent orders reuse identifiers. Their events may interleave differently per source.
func sample(source string) string {
	ctp := source + "\tR_1-a\tCTP\t20280229\trb2805\t000001\tA99\tBUY\t3401\t1\t"
	tap := source + "\tR_1-a\tTAP\t20280301\tCLJ8\t000001\tA99\tBUY\t7820\t1\t"
	working, canceled := "WORKING\t0\n", "CANCELED\t0\n"
	if source == "platform" {
		return header + tap + working + tap + canceled + ctp + working + ctp + canceled
	}
	return header + ctp + working + tap + working + ctp + canceled + tap + canceled
}

func inputs(t *testing.T, change func(source, data string) string) string {
	t.Helper()
	dir := t.TempDir()
	for _, source := range []string{"client", "platform", "counter"} {
		data := sample(source)
		if change != nil {
			data = change(source, data)
		}
		if err := os.WriteFile(filepath.Join(dir, source+".tsv"), []byte(data), 0600); err != nil {
			t.Fatal(err)
		}
	}
	return dir
}

func TestReportIndependentVendors(t *testing.T) {
	dir := inputs(t, nil)
	for _, args := range [][]string{{dir}, {dir, "R_1-a"}} {
		var out bytes.Buffer
		if err := run(args, &out); err != nil {
			t.Fatal(err)
		}
		for _, token := range []string{"<!doctype html>", "R_1-a", "CTP", "TAP", "rb2805", "CLJ8", "20280229", "20280301", "000001", "A99", "3401", "7820", "WORKING", "CANCELED", "client.tsv", "platform.tsv", "counter.tsv", "仅本地模拟", "无真实性签名", "无准入权", "</html>"} {
			if !strings.Contains(out.String(), token) {
				t.Errorf("missing %q", token)
			}
		}
	}
	for _, src := range []string{"client", "platform", "counter"} {
		got, err := os.ReadFile(filepath.Join(dir, src+".tsv"))
		if err != nil || string(got) != sample(src) {
			t.Errorf("changed input %s", src)
		}
	}
}

func reject(t *testing.T, args ...string) {
	t.Helper()
	var out bytes.Buffer
	if err := run(args, &out); err == nil || out.Len() != 0 {
		t.Fatalf("bad input: err=%v, wrote %d bytes", err, out.Len())
	}
}

func TestRejectMissingOrWrongRun(t *testing.T) {
	dir := inputs(t, nil)
	reject(t)
	reject(t, dir, "")
	reject(t, dir, "R_1-b")
	reject(t, dir, "R_1-a", "extra")
	name := filepath.Join(dir, "platform.tsv")
	if err := os.Rename(name, name+".old"); err != nil {
		t.Fatal(err)
	}
	reject(t, dir)
	if err := os.Symlink(name+".old", name); err != nil {
		t.Fatal(err)
	}
	reject(t, dir)
}

func TestRejectInvalidReports(t *testing.T) {
	// Corrupt all three alike so simple equality cannot pass these cases.
	for _, tc := range []struct{ label, old, new string }{
		{"header", "source", "SOURCE"}, {"BOM", "source", "\ufeffsource"}, {"CRLF", "\n", "\r\n"},
		{"unknown vendor", "CTP", "FIX"}, {"missing vendor", "CTP", "TAP"}, {"bad day", "20280229", "20270229"},
		{"year zero", "20280229", "00000101"}, {"bad run", "R_1-a", "a/b"}, {"long run", "R_1-a", strings.Repeat("a", 33)},
		{"empty run", "R_1-a", ""}, {"symbol", "CLJ8", "CL-8"}, {"long symbol", "CLJ8", strings.Repeat("Z", 25)},
		{"ref", "000001", "00000A"}, {"short ref", "000001", "0123"}, {"long sys", "A99", "A123456789012"},
		{"non ascii", "A99", "单"}, {"side", "BUY", "SELL"}, {"negative price", "3401", "-1"},
		{"zero", "3401", "0"}, {"overflow", "3401", "9223372036854775808"}, {"fraction", "3401", "1.1"},
		{"lots", "\t1\tWORKING", "\t2\tWORKING"}, {"filled", "CANCELED\t0", "CANCELED\t1"},
		{"reversed", "WORKING", "CANCELED"}, {"replay", "CANCELED", "WORKING"}, {"unknown", "WORKING", "PENDING"},
		{"extra column", "WORKING", "WORKING\t0"}, {"missing column", "WORKING\t0", "WORKING"},
	} {
		t.Run(tc.label, func(t *testing.T) {
			reject(t, inputs(t, func(_, s string) string { return strings.ReplaceAll(s, tc.old, tc.new) }))
		})
	}
}

func TestRejectDisagreement(t *testing.T) {
	for _, src := range []string{"client", "platform", "counter"} {
		for _, tc := range []struct{ label, old, new string }{
			{"source", src + "\t", "other\t"}, {"run", "R_1-a", "R_2-a"}, {"day", "20280229", "20280228"},
			{"symbol", "CLJ8", "CLJ9"}, {"ref", "000001", "000002"}, {"sys", "A99", "B99"}, {"price", "3401", "3402"},
		} {
			t.Run(src+"/"+tc.label, func(t *testing.T) {
				reject(t, inputs(t, func(source, s string) string {
					if src == source {
						return strings.ReplaceAll(s, tc.old, tc.new)
					}
					return s
				}))
			})
		}
	}
}

func TestRejectMixedOrIncompleteHistory(t *testing.T) {
	for label, change := range map[string]func(string) string{
		"mixed order": func(s string) string { return strings.Replace(s, "A99", "A98", 1) },
		"mixed run":   func(s string) string { return strings.ReplaceAll(s, "R_1-a\tTAP", "R_2-a\tTAP") },
		"missing LF":  func(s string) string { return strings.TrimSuffix(s, "\n") },
		"missing row": func(s string) string { return strings.Join(strings.Split(s, "\n")[:4], "\n") + "\n" },
		"extra row":   func(s string) string { return s + strings.Split(s, "\n")[1] + "\n" },
		"oversize":    func(s string) string { return s + strings.Repeat("X", 4096) },
	} {
		t.Run(label, func(t *testing.T) {
			reject(t, inputs(t, func(_, s string) string { return change(s) }))
		})
	}
}

package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"gtrader/manager/internal/uatorders"
)

func setUAT(t *testing.T, dir, run, source, vendor string) {
	t.Helper()
	t.Setenv("MANAGER_UAT_DIR", dir)
	t.Setenv("MANAGER_UAT_RUN", run)
	t.Setenv("MANAGER_UAT_SOURCE", source)
	t.Setenv("MANAGER_UAT_VENDOR", vendor)
}

func TestUATConfiguration(t *testing.T) {
	setUAT(t, "", "", "", "")
	if batch, err := configuredUAT(); err != nil || batch != nil {
		t.Fatal("UAT must default to disabled")
	}
	dir := t.TempDir()
	for _, test := range []struct{ dir, run, source, vendor string }{
		{dir, "", "", ""}, {"", "batch", "", ""}, {"relative", "batch", "", ""},
		{dir, "wrong/run", "", ""}, {dir, "batch", "live", "CTP"},
		{dir, "batch", "offline", "TAP"}, {dir, "batch", "", "CTP"},
		{dir, "batch", "simulator", ""}, {dir, "batch", "simulator", "FIX"},
	} {
		setUAT(t, test.dir, test.run, test.source, test.vendor)
		if batch, err := configuredUAT(); err == nil || batch != nil {
			t.Errorf("accepted invalid source %+v", test)
		}
	}
}

func writeUAT(t *testing.T, dir string, vendors ...string) {
	t.Helper()
	for _, source := range []string{"client", "platform", "counter"} {
		data := "source\trun\tvendor\tday\tsymbol\tref\tsys\tside\tprice_ticks\tlots\tstate\tfilled\n"
		for _, vendor := range vendors {
			ref, sys := "000042", "A42"
			if len(vendors) == 1 {
				ref, sys = "000000000042", "           A00000042"
			}
			prefix := source + "\tbatch\t" + vendor + "\t20261230\trb2705\t" + ref + "\t" + sys + "\tBUY\t9223372036854775807\t1\t"
			data += prefix + "WORKING\t0\n" + prefix + "CANCELED\t0\n"
		}
		if err := os.WriteFile(filepath.Join(dir, source+".tsv"), []byte(data), 0600); err != nil {
			t.Fatal(err)
		}
	}
}

func TestUATSingleSimulator(t *testing.T) {
	for _, vendor := range []string{"CTP", "TAP"} {
		t.Run(vendor, func(t *testing.T) {
			dir := t.TempDir()
			writeUAT(t, dir, vendor)
			batch, err := uatorders.NewBatch(dir, "batch", "simulator", vendor)
			if err != nil {
				t.Fatal(err)
			}
			report, err := batch.Read()
			if err != nil {
				t.Fatal(err)
			}
			if report.Source != "simulator" || len(report.Orders) != 1 || len(report.Orders[vendor]) != 3 || report.Orders[vendor][2].Canceled.Sys != "           A00000042" {
				t.Fatalf("wrong snapshot %+v", report)
			}
			if _, err := uatorders.Offline(dir, "batch"); err == nil {
				t.Fatal("accepted simulator as offline")
			}
			path := filepath.Join(dir, "counter.tsv")
			data, err := os.ReadFile(path)
			if err != nil {
				t.Fatal(err)
			}
			for _, bad := range []struct{ old, new string }{
				{"           A", "          A"}, {"           A", "            A"}, {"           A", "A "},
				{"000000000042", "0000000000042"}, {"000000000042", "00000000004a"},
				{"batch", "stale"}, {vendor, "FIX"}, {"CANCELED", "WORKING"},
			} {
				if err := os.WriteFile(path, []byte(strings.ReplaceAll(string(data), bad.old, bad.new)), 0600); err != nil {
					t.Fatal(err)
				}
				if got, err := batch.Read(); err == nil || got != nil {
					t.Errorf("accepted %+v", bad)
				}
			}
			other := "CTP"
			if vendor == "CTP" {
				other = "TAP"
			}
			writeUAT(t, dir, other)
			if _, err := batch.Read(); err == nil {
				t.Fatal("accepted wrong vendor")
			}
			writeUAT(t, dir, "CTP", "TAP")
			if _, err := batch.Read(); err == nil {
				t.Fatal("accepted dual offline batch as simulator")
			}
		})
	}
}

func TestUATOrdersAPI(t *testing.T) {
	db := testDB(t)
	setUAT(t, "", "", "", "")
	const path = "uat/orders"
	client := clientFixture{t: t, r: testRouter(t, db)}
	client.signIn("admin")
	if strings.Contains(client.call("GET", "me", "", 200).Body.String(), "uatOrders") {
		t.Fatal("disabled but advertised")
	}
	client.call("GET", path, "", 404)

	dir := t.TempDir()
	writeUAT(t, dir, "CTP", "TAP")
	setUAT(t, dir, "batch", "", "")
	client = clientFixture{t: t, r: testRouter(t, db)}
	setUAT(t, "", "", "", "") // Settings stay pinned for this server instance.
	client.call("GET", path, "", 401)
	client.signIn("viewer")
	if strings.Contains(client.call("GET", "me", "", 200).Body.String(), "uatOrders") {
		t.Fatal("viewer saw UAT entry")
	}
	client.call("GET", path, "", 403)
	client.signIn("admin")
	if !strings.Contains(client.call("GET", "me", "", 200).Body.String(), `"uatOrders":true`) {
		t.Fatal("missing UAT entry")
	}
	client.call("POST", path, "{}", 404)
	client.call("GET", path+"?run=other&dir=other", "", 400)
	client.call("GET", path, `{"source":"simulator"}`, 400)
	w := client.call("GET", path, "", 200)
	var payload struct {
		Run, Source string
		CheckedAt   time.Time
		Signed      *bool
		ReadOnly    bool
		Orders      map[string][]uatorders.History
	}
	if err := json.Unmarshal(w.Body.Bytes(), &payload); err != nil {
		t.Fatal(err)
	}
	if w.Header().Get("Cache-Control") != "no-store" || payload.Run != "batch" || payload.Source != "offline" || payload.CheckedAt.IsZero() || payload.Signed == nil || *payload.Signed || !payload.ReadOnly || len(payload.Orders) != 2 {
		t.Fatalf("bad UAT response %s", w.Body)
	}
	for _, vendor := range []string{"CTP", "TAP"} {
		rows := payload.Orders[vendor]
		if len(rows) != 3 || rows[0].Working.Ref != "000042" || rows[2].Canceled.Price != "9223372036854775807" || rows[1].Canceled.State != "CANCELED" {
			t.Fatalf("bad histories %+v", rows)
		}
	}
	file := filepath.Join(dir, "counter.tsv")
	data, err := os.ReadFile(file)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(file, []byte(strings.ReplaceAll(string(data), "A42", "A43")), 0600); err != nil {
		t.Fatal(err)
	}
	body := client.call("GET", path, "", 409).Body.String()
	if !strings.Contains(body, "sys 不一致") || !strings.Contains(body, "counter.tsv") || strings.Contains(body, "orders") || strings.Contains(body, "A42") {
		t.Fatalf("partial or stale result: %s", body)
	}
	if err := os.Remove(file); err != nil {
		t.Fatal(err)
	}
	if strings.Contains(client.call("GET", path, "", 409).Body.String(), dir) {
		t.Fatal("exposed server directory")
	}
}

func TestUATDoesNotEstablishRuntimeEvidence(t *testing.T) {
	t.Setenv("MANAGER_DATA_PROFILE", "runtime")
	t.Setenv("MANAGER_OBSERVATION_RUN", "separate-run")
	t.Setenv("MANAGER_OBSERVATION_DIR", t.TempDir())
	dir := t.TempDir()
	writeUAT(t, dir, "CTP")
	setUAT(t, dir, "batch", "simulator", "CTP")
	db := profileDB(t)
	client := clientFixture{t: t, r: testRouter(t, db)}
	client.signIn("admin")
	client.call("GET", "run/records", "", 409)
	body := client.call("GET", "uat/orders", "", 200).Body.String()
	if !strings.Contains(body, `"source":"simulator"`) || !strings.Contains(body, `"sys":"           A00000042"`) || strings.Contains(body, "TAP") {
		t.Fatalf("wrong simulator view %s", body)
	}
	client.call("GET", "run/records", "", 409)
	client.call("GET", "accounts", "", 404)
}

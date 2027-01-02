package main

import (
	"encoding/json"
	"fmt"
	"maps"
	"strings"
	"testing"
	"time"

	"github.com/xuri/excelize/v2"
)

func bulkBody(t *testing.T, data any) string {
	t.Helper()
	body, err := json.Marshal(data)
	if err != nil {
		t.Fatal(err)
	}
	return string(body)
}

func previewFile(t *testing.T, c *clientFixture, kind, format string, content []byte) (bulkRequest, []bulkChange) {
	t.Helper()
	req := bulkRequest{Format: format, Content: content}
	w := c.call("POST", "ops/"+kind+"/import/preview", bulkBody(t, req), 200)
	var preview struct {
		PreviewID string
		Changes   []bulkChange
		Total     int
	}
	if err := json.Unmarshal(w.Body.Bytes(), &preview); err != nil || preview.Total == 0 || (len(preview.Changes) > 0) != (preview.PreviewID != "") {
		t.Fatalf("invalid preview %v: %.200s", err, w.Body)
	}
	req.PreviewID, req.Reason = preview.PreviewID, "离线批量核对"
	return req, preview.Changes
}

func TestBulkTransactionsAndRestore(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	const header = "code,name,version\n"
	const csv = header + "ZZTEST,新分类,0\nINDEX,调整测试,1\nMETAL,金属期货,1\n"
	const apply = "ops/category/import/apply"
	req, changes := previewFile(t, &c, "category", "csv", []byte(csv))
	if len(changes) != 2 || changes[0].Line != 2 || changes[0].Before != nil || changes[1].Before == nil || changes[1].Before.Fields["name"] != "股指期货" || changes[1].After.Version != 2 {
		t.Fatalf("incorrect preview %+v", changes)
	}
	count := func(sql string, want int) {
		t.Helper()
		var got int
		if err := db.QueryRow(t.Context(), "SELECT count(*) FROM "+sql).Scan(&got); err != nil || got != want {
			t.Fatalf("count for %s: got %d, want %d, err %v", sql, got, want, err)
		}
	}
	count("manager_ops_category WHERE code='ZZTEST' OR version>1", 0)
	count("manager_audit WHERE reason='导入预览'", 0)
	w := c.call("POST", apply, bulkBody(t, req), 200)
	count("manager_ops_category WHERE code='ZZTEST' OR version>1", 2)
	events := readAudit(t, &c, "requestId="+w.Header().Get("X-Request-ID"), 3)
	if events[0].Action != "批量导入品种类别" {
		t.Fatal("missing batch audit")
	}
	c.call("POST", apply, bulkBody(t, req), 409)
	history := c.call("GET", "ops/category/versions?code=INDEX", "", 200)
	var versions struct{ Items []bulkVersion }
	if err := json.Unmarshal(history.Body.Bytes(), &versions); err != nil || len(versions.Items) != 1 || versions.Items[0].Record.Version != 1 || strings.Contains(history.Body.String(), "admin") || strings.Contains(history.Body.String(), "离线批量核对") {
		t.Fatalf("expected business-only version: %s", history.Body)
	}
	path := "ops/category/rollback/" + versions.Items[0].ID
	const restore = `{"fields":{"code":"INDEX","name":"调整测试"},"version":2,"reason":"恢复原字段"}`
	c.call("POST", path, strings.Replace(restore, "INDEX", "ZZTEST", 1), 404)
	c.call("POST", path, strings.Replace(restore, "调整测试", "不匹配", 1), 409)
	c.call("POST", path, restore, 200)
	c.call("POST", path, restore, 409)
	count("manager_ops_category WHERE code='INDEX' AND version=3 AND name='股指期货'", 1)
	count("manager_audit WHERE target='INDEX' AND reason='恢复原字段' AND result='success'", 2)
	count("manager_ops_category WHERE code='METAL' AND version=1", 1)
}

func TestBulkRejectReplacementStaleAndInvalidReferences(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("admin")
	const csv = "code,name,version\nAAATEST,第一条,0\nINDEX,另一分类,1\n"
	const apply = "ops/category/import/apply"
	req, _ := previewFile(t, &c, "category", "csv", []byte(csv))
	replaced := req
	replaced.Content = []byte(strings.Replace(csv, "第一条", "文件已换", 1))
	c.call("POST", apply, bulkBody(t, replaced), 409)
	c.call("POST", apply, bulkBody(t, req), 409)
	req, _ = previewFile(t, &c, "category", "csv", []byte(csv))
	c.call("PUT", "ops/category", `{"fields":{"code":"INDEX","name":"并行修订"},"version":1,"reason":"测试"}`, 200)
	rejected := c.call("POST", apply, bulkBody(t, req), 409)
	if !strings.Contains(rejected.Body.String(), "第 3 行") {
		t.Fatal(rejected.Body.String())
	}
	if w := c.call("GET", "ops/category?q=AAATEST", "", 200); !strings.Contains(w.Body.String(), `"total":0`) {
		t.Fatal("earlier record survived failed batch")
	}
	if w := c.call("GET", "ops/category?q=INDEX", "", 200); !strings.Contains(w.Body.String(), "并行修订") {
		t.Fatal("overwrote newer version")
	}
	readAudit(t, &c, "requestId="+rejected.Header().Get("X-Request-ID")+"&result=rejected", 1)
	readAudit(t, &c, "target=AAATEST", 0)
	bad := bulkRequest{Format: "csv", Content: []byte("code,product,expires,multiplier,tick,lasttrade,version\nAAA,IF,2027-01-01,1,0.00000001,,0\nZZZ,NOTFOUND,2027-01-01,1,0.5,,0\n")}
	c.call("POST", "ops/contract/import/preview", bulkBody(t, bad), 400)
	if w := c.call("GET", "ops/contract?code=AAA", "", 200); !strings.Contains(w.Body.String(), `"total":0`) {
		t.Fatal("bad FK left committed data")
	}
}

func TestBulkExportRoundTripAndPermissions(t *testing.T) {
	db := testDB(t)
	c := clientFixture{t: t, r: testRouter(t, db)}
	c.signIn("viewer")
	c.call("GET", "ops/fx/export?format=csv", "", 403)
	c.call("POST", "ops/fx/import/preview", "{}", 403)
	c.call("POST", "ops/fx/import/apply", "{}", 403)
	c.call("GET", "ops/fx/versions", "", 403)
	c.call("POST", "ops/fx/rollback/1", "{}", 403)
	c.signIn("admin")
	c.call("GET", "ops/parameter/export", "", 404)
	c.call("POST", "ops/parameter/import/preview", "{}", 404)
	c.call("GET", "ops/fx/export?format=pdf", "", 400)
	readAudit(t, &c, "action=导出汇率&result=rejected", 2)
	for _, format := range []string{"csv", "xlsx"} {
		w := c.call("GET", "ops/fx/export?base=USD&quote=CNY&basis=settlement&day=2026-12-25&q=USD&format="+format, "", 200)
		if !strings.Contains(w.Header().Get("Content-Disposition"), "fx."+format) {
			t.Fatal("missing download filename")
		}
		records, err := bulkDecode(opsTables["fx"], format, w.Body.Bytes(), "预览")
		if err != nil || len(records) != 1 || records[0].Fields["rate"] != "7.20190000" || records[0].Fields["basis"] != "settlement" {
			t.Fatalf("bad filtered %s: %+v %v", format, records, err)
		}
		_, changes := previewFile(t, &c, "fx", format, w.Body.Bytes())
		if len(changes) != 0 {
			t.Fatalf("unchanged %s must be skipped", format)
		}
		records[0].Fields["rate"] = "0.00000001"
		file, err := bulkEncode(opsTables["fx"], []opsRecord{records[0].opsRecord}, format)
		if err != nil {
			t.Fatal(err)
		}
		_, changes = previewFile(t, &c, "fx", format, file)
		if len(changes) != 1 || changes[0].After.Fields["rate"] != "0.00000001" {
			t.Fatalf("inexact %s preview", format)
		}
	}
}

func TestBulkFileLimitsAndText(t *testing.T) {
	table := opsTables["category"]
	for _, format := range []string{"csv", "xlsx"} {
		input := []opsRecord{{Fields: map[string]string{"code": "AAA", "name": "=文本,含逗号"}, Version: 1}, {Fields: map[string]string{"code": "BBB", "name": "'+例"}, Version: 2}}
		file, err := bulkEncode(table, input, format)
		if err != nil {
			t.Fatal(err)
		}
		if format == "csv" && !strings.Contains(string(file), "'=文本") {
			t.Fatal("unsafe spreadsheet prefix")
		}
		rows, err := bulkDecode(table, format, file, "测试")
		if err != nil || len(rows) != len(input) {
			t.Fatalf("round trip: %v", err)
		}
		for i, r := range rows {
			if !maps.Equal(r.Fields, input[i].Fields) || r.Version != input[i].Version {
				t.Fatalf("changed %s record %+v", format, r)
			}
		}
	}
	for _, bad := range []string{
		"name,code,version\n示例,AAA,1",
		"code,name,version\n",
		"code,name,version\nZZ,重复,1\nZZ,重复,2",
		"code,name,version\nZZ,文本,-2",
		"code,name,version\nZZ,文本,1e4",
		"code,name,version\nZZ,少列",
		"code,name,version\n" + strings.Repeat("AAA,文本,1\n", bulkMaxRows+1),
	} {
		if _, err := bulkDecode(table, "csv", []byte(bad), "测试"); err == nil {
			t.Fatalf("accepted invalid CSV: %.80s", bad)
		}
	}
	file := excelize.NewFile()
	defer file.Close()
	for i, row := range [][]string{{"code", "name", "version"}, {"AA", "示例", "1"}} {
		if err := file.SetSheetRow("Sheet1", fmt.Sprintf("A%d", i+1), &row); err != nil {
			t.Fatal(err)
		}
	}
	if err := file.SetCellFormula("Sheet1", "B2", "1+2"); err != nil {
		t.Fatal(err)
	}
	buf, err := file.WriteToBuffer()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := bulkDecode(table, "xlsx", buf.Bytes(), "测试"); err == nil {
		t.Fatal("accepted formula cell")
	}
}

func TestBulkSingleUsePreview(t *testing.T) {
	s := bulkService{previews: map[string]bulkPreview{}}
	req := bulkRequest{Format: "csv", Content: []byte("A")}
	key := "sample/fx"
	req.PreviewID = s.remember(key, req)
	if s.consume("other/fx", req) || s.consume("sample/region", req) {
		t.Fatal("preview shared across users or categories")
	}
	old := s.previews[key]
	old.expires = time.Now().Add(-time.Second)
	s.previews[key] = old
	if s.consume(key, req) {
		t.Fatal("expired preview accepted")
	}
	req.PreviewID = s.remember(key, req)
	got := make(chan bool, 2)
	for range 2 {
		go func() { got <- s.consume(key, req) }()
	}
	if a, b := <-got, <-got; a == b {
		t.Fatal("only one concurrent confirmation may succeed")
	}
}

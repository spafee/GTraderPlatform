// Command uat-orders compares three completed UAT snapshots without contacting any service.
package main

import (
	"bytes"
	_ "embed"
	"fmt"
	"html/template"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"time"
)

//go:embed report.html
var page string

var (
	runID     = regexp.MustCompile("^[A-Za-z0-9_-]{1,32}$")
	symbol    = regexp.MustCompile("^[A-Za-z0-9]{1,24}$")
	reference = regexp.MustCompile("^[0-9]{6}$")
	systemID  = regexp.MustCompile("^[A-Za-z0-9]{1,12}$")
)

const columns = "source\trun\tvendor\tday\tsymbol\tref\tsys\tside\tprice_ticks\tlots\tstate\tfilled"

// Each event keeps its original source line for the operator's independent review.
type event struct {
	Source, Run, Vendor, Day string
	Symbol, Ref, Sys         string
	Side, Price, Lots        string
	State, Filled            string
	Line                     int
}

type history struct {
	Working, Canceled event
}

type report struct {
	Run    string
	Pinned bool
	Orders map[string][]history
}

func main() {
	if err := run(os.Args[1:], os.Stdout); err != nil {
		fmt.Fprintln(os.Stderr, "核对失败：", err)
		os.Exit(1)
	}
}

func run(args []string, out io.Writer) error {
	if len(args) < 1 || len(args) > 2 || args[0] == "" {
		return fmt.Errorf("用法：uat-orders <目录> [预期批次]")
	}
	result := report{Pinned: len(args) == 2, Orders: make(map[string][]history)}
	if result.Pinned {
		result.Run = args[1]
		if !runID.MatchString(result.Run) {
			return fmt.Errorf("预期批次格式错误")
		}
	}
	for _, src := range []string{"client", "platform", "counter"} {
		orders, err := readSnapshot(filepath.Join(args[0], src+".tsv"), src)
		if err != nil {
			return fmt.Errorf("%s.tsv：%w", src, err)
		}
		for _, vendor := range []string{"CTP", "TAP"} {
			pair := orders[vendor]
			if result.Run == "" {
				result.Run = pair.Working.Run
			}
			if result.Run != pair.Working.Run {
				return fmt.Errorf("%s.tsv 第 %d 行批次不符", src, pair.Working.Line)
			}
			previous := result.Orders[vendor]
			if len(previous) > 0 {
				if err := compare(previous[0].Working, pair.Working); err != nil {
					return err
				}
			}
			result.Orders[vendor] = append(previous, pair)
		}
	}
	tmpl, err := template.New("report").Parse(page)
	if err != nil {
		return err
	}
	var buf bytes.Buffer
	if err := tmpl.Execute(&buf, result); err != nil {
		return err
	}
	_, err = buf.WriteTo(out)
	return err
}

func readSnapshot(path, source string) (map[string]history, error) {
	const limit = 1024
	info, err := os.Lstat(path)
	if err != nil {
		return nil, err
	}
	if !info.Mode().IsRegular() || info.Size() > limit {
		return nil, fmt.Errorf("要求不超过 %d 字节的普通文件", limit)
	}
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	data, err := io.ReadAll(io.LimitReader(f, limit+1))
	if err != nil {
		return nil, err
	}
	after, err := f.Stat()
	if err != nil {
		return nil, err
	}
	if !os.SameFile(info, after) || !info.ModTime().Equal(after.ModTime()) || info.Size() != int64(len(data)) || after.Size() != info.Size() {
		return nil, fmt.Errorf("文件在读取期间发生变化")
	}
	lines := strings.Split(string(data), "\n")
	if len(lines) != 6 || lines[0] != columns || lines[5] != "" {
		return nil, fmt.Errorf("需要指定表头和四行记录，每行以 LF 结束")
	}
	orders := make(map[string]history)
	for i, line := range lines[1:5] {
		e, err := decode(line, i+2, source)
		if err != nil {
			return nil, fmt.Errorf("第 %d 行：%w", i+2, err)
		}
		h := orders[e.Vendor]
		switch {
		case h.Working.Line == 0 && e.State == "WORKING":
			h.Working = e
		case h.Working.Line != 0 && h.Canceled.Line == 0 && e.State == "CANCELED":
			if err := compare(h.Working, e); err != nil {
				return nil, err
			}
			h.Canceled = e
		default:
			return nil, fmt.Errorf("第 %d 行 %s 应按顺序各有一次 WORKING 和 CANCELED", e.Line, e.Vendor)
		}
		orders[e.Vendor] = h
	}
	// Exactly four events, two allowed vendors, at most one ordered pair each.
	return orders, nil
}

func decode(line string, n int, source string) (event, error) {
	fields := strings.Split(line, "\t")
	if len(fields) != 12 {
		return event{}, fmt.Errorf("需要 12 列")
	}
	e := event{
		Source: fields[0], Run: fields[1], Vendor: fields[2], Day: fields[3],
		Symbol: fields[4], Ref: fields[5], Sys: fields[6],
		Side: fields[7], Price: fields[8], Lots: fields[9],
		State: fields[10], Filled: fields[11], Line: n,
	}
	day, dayErr := time.Parse("20060102", e.Day)
	price, priceErr := strconv.ParseInt(e.Price, 10, 64)
	switch {
	case e.Source != source:
		return event{}, fmt.Errorf("source 不符")
	case !runID.MatchString(e.Run):
		return event{}, fmt.Errorf("run 无效")
	case e.Vendor != "CTP" && e.Vendor != "TAP":
		return event{}, fmt.Errorf("vendor 无效")
	case dayErr != nil || day.Year() == 0:
		return event{}, fmt.Errorf("day 无效")
	case !symbol.MatchString(e.Symbol):
		return event{}, fmt.Errorf("symbol 无效")
	case !reference.MatchString(e.Ref):
		return event{}, fmt.Errorf("ref 无效")
	case !systemID.MatchString(e.Sys):
		return event{}, fmt.Errorf("sys 无效")
	case priceErr != nil || price <= 0 || strconv.FormatInt(price, 10) != e.Price:
		return event{}, fmt.Errorf("price_ticks 无效")
	case e.Side != "BUY" || e.Lots != "1" || e.Filled != "0":
		return event{}, fmt.Errorf("要求 BUY、1 手、成交 0 手")
	}
	return e, nil
}

// State transitions and fixed quantities are checked on each input before joining by vendor.
func compare(a, b event) error {
	for _, f := range []struct{ name, x, y string }{
		{"run", a.Run, b.Run}, {"day", a.Day, b.Day}, {"symbol", a.Symbol, b.Symbol},
		{"ref", a.Ref, b.Ref}, {"sys", a.Sys, b.Sys}, {"price_ticks", a.Price, b.Price},
	} {
		if f.x != f.y {
			return fmt.Errorf("%s %s 不一致（%s.tsv 第 %d 行与 %s.tsv 第 %d 行）", a.Vendor, f.name, a.Source, a.Line, b.Source, b.Line)
		}
	}
	return nil
}

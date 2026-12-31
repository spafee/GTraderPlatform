// Package uatorders reconciles completed snapshots and explicitly configured Qt mirrors. It grants no trading or ledger authority.
package uatorders

import (
	"fmt"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"
)

var (
	runID           = regexp.MustCompile("^[A-Za-z0-9_-]{1,32}$")
	symbol          = regexp.MustCompile("^[A-Za-z0-9]{1,24}$")
	reference       = regexp.MustCompile("^[0-9]{6}$")
	systemID        = regexp.MustCompile("^[A-Za-z0-9]{1,12}$")
	simulatorRef    = regexp.MustCompile("^[0-9]{1,12}$")
	simulatorSystem = regexp.MustCompile("^ *[A-Za-z0-9]+$")
)

const columns = "source\trun\tvendor\tday\tsymbol\tref\tsys\tside\tprice_ticks\tlots\tstate\tfilled"

// Event keeps exact wire identifiers, decimal strings and the original line number.
type Event struct {
	Source string `json:"source"`
	Run    string `json:"run"`
	Vendor string `json:"vendor"`
	Day    string `json:"day"`
	Symbol string `json:"symbol"`
	Ref    string `json:"ref"`
	Sys    string `json:"sys"`
	Side   string `json:"side"`
	Price  string `json:"priceTicks"`
	Lots   string `json:"lots"`
	State  string `json:"state"`
	Filled string `json:"filled"`
	Line   int    `json:"line"`
}

type History struct {
	Working  Event `json:"working"`
	Canceled Event `json:"canceled"`
}

type Report struct {
	Stage  string               `json:"stage,omitempty"`
	Run    string               `json:"run"`
	Pinned bool                 `json:"-"`
	Source string               `json:"source"`
	Orders map[string][]History `json:"orders"`
}

// Batch configuration is fixed at startup. Only the offline CLI may omit an expected run.
type Batch struct {
	dir, run, source string
	vendors          []string
	mirror           *qtMirror
}

func NewBatch(dir, run, source, vendor string) (*Batch, error) {
	if !filepath.IsAbs(dir) || !runID.MatchString(run) {
		return nil, fmt.Errorf("需要 MANAGER_UAT_DIR 绝对路径和有效的 MANAGER_UAT_RUN")
	}
	switch {
	case (source == "" || source == "offline") && vendor == "":
		return offlineBatch(dir, run), nil
	case (source == "qt" || source == "qt-simulator" || source == "qt-replay") && (vendor == "CTP" || vendor == "TAP"):
		return &Batch{dir, run, source, []string{vendor}, &qtMirror{}}, nil
	case source == "simulator" && (vendor == "CTP" || vendor == "TAP"):
		return &Batch{dir, run, source, []string{vendor}, nil}, nil
	default:
		return nil, fmt.Errorf("MANAGER_UAT_SOURCE 与 MANAGER_UAT_VENDOR 不匹配")
	}
}

func offlineBatch(dir, run string) *Batch {
	return &Batch{dir, run, "offline", []string{"CTP", "TAP"}, nil}
}

func Offline(dir, run string) (*Report, error) {
	if run != "" && !runID.MatchString(run) {
		return nil, fmt.Errorf("预期批次格式错误")
	}
	return offlineBatch(dir, run).Read()
}

func (b *Batch) Read() (*Report, error) {
	if b.mirror != nil {
		return b.readQt()
	}
	result := &Report{Run: b.run, Source: b.source, Pinned: b.run != "", Orders: make(map[string][]History)}
	for _, src := range []string{"client", "platform", "counter"} {
		orders, err := b.readSnapshot(filepath.Join(b.dir, src+".tsv"), src)
		if err != nil {
			return nil, fmt.Errorf("%s.tsv：%w", src, err)
		}
		for _, vendor := range b.vendors {
			pair := orders[vendor]
			if result.Run == "" {
				result.Run = pair.Working.Run
			}
			if result.Run != pair.Working.Run {
				return nil, fmt.Errorf("%s.tsv 第 %d 行批次不符", src, pair.Working.Line)
			}
			previous := result.Orders[vendor]
			if len(previous) > 0 {
				if err := compare(previous[0].Working, pair.Working); err != nil {
					return nil, err
				}
			}
			result.Orders[vendor] = append(previous, pair)
		}
	}
	return result, nil
}

func (b *Batch) readSnapshot(path, source string) (map[string]History, error) {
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
	if len(lines) != 2*len(b.vendors)+2 || lines[0] != columns || lines[len(lines)-1] != "" {
		if b.source == "simulator" {
			return nil, fmt.Errorf("需要指定表头和两行记录，每行以 LF 结束")
		}
		return nil, fmt.Errorf("需要指定表头和四行记录，每行以 LF 结束")
	}
	orders := make(map[string]History)
	for i, line := range lines[1 : len(lines)-1] {
		e, err := b.decode(line, i+2, source)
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
	// Exactly two events per allowed vendor, at most one ordered pair each.
	return orders, nil
}

func (b *Batch) decode(line string, n int, source string) (Event, error) {
	fields := strings.Split(line, "\t")
	if len(fields) != 12 {
		return Event{}, fmt.Errorf("需要 12 列")
	}
	e := Event{
		Source: fields[0], Run: fields[1], Vendor: fields[2], Day: fields[3],
		Symbol: fields[4], Ref: fields[5], Sys: fields[6],
		Side: fields[7], Price: fields[8], Lots: fields[9],
		State: fields[10], Filled: fields[11], Line: n,
	}
	refOK, sysOK := reference.MatchString(e.Ref), systemID.MatchString(e.Sys)
	if b.source == "simulator" || b.source == "qt-simulator" || b.source == "qt-replay" {
		refOK = simulatorRef.MatchString(e.Ref)
		sysOK = len(e.Sys) <= 20 && simulatorSystem.MatchString(e.Sys)
	}
	day, dayErr := time.Parse("20060102", e.Day)
	price, priceErr := strconv.ParseInt(e.Price, 10, 64)
	switch {
	case e.Source != source:
		return Event{}, fmt.Errorf("source 不符")
	case !runID.MatchString(e.Run):
		return Event{}, fmt.Errorf("run 无效")
	case !slices.Contains(b.vendors, e.Vendor):
		return Event{}, fmt.Errorf("vendor 无效")
	case dayErr != nil || day.Year() == 0:
		return Event{}, fmt.Errorf("day 无效")
	case !symbol.MatchString(e.Symbol):
		return Event{}, fmt.Errorf("symbol 无效")
	case !refOK:
		return Event{}, fmt.Errorf("ref 无效")
	case !sysOK:
		return Event{}, fmt.Errorf("sys 无效")
	case priceErr != nil || price <= 0 || strconv.FormatInt(price, 10) != e.Price:
		return Event{}, fmt.Errorf("price_ticks 无效")
	case e.Side != "BUY" || e.Lots != "1" || e.Filled != "0":
		return Event{}, fmt.Errorf("要求 BUY、1 手、成交 0 手")
	}
	return e, nil
}

// State transitions and fixed quantities are checked on each input before joining by vendor.
func compare(a, b Event) error {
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

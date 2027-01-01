package main

import (
	"context"
	"encoding/csv"
	"io"
	"regexp"
	"slices"
	"sort"
	"strings"

	"github.com/jackc/pgx/v5"
)

type counterClose struct {
	Code        string   `json:"code"`
	External    string   `json:"external"`
	Vendor      string   `json:"vendor"`
	Broker      string   `json:"broker"`
	Snapshot    string   `json:"snapshot"`
	Template    string   `json:"template"`
	CSV         string   `json:"csv"`
	ID          string   `json:"id"`
	Author      string   `json:"author"`
	Reviewer    string   `json:"reviewer"`
	Reason      string   `json:"reason"`
	Stale       bool     `json:"stale"`
	Differences []string `json:"differences"`
	Issue       string   `json:"issue"`
	books       []closingBook
	basis       string
	expected    map[[8]string][]string
}

var clearingColumns = []string{"day", "counter", "vendor", "broker", "external", "market", "contract", "currency", "closingLots", "holdingPnl", "closePnl", "exchangeCost", "opening", "netTransfers", "closing"}
var clearingNumber = regexp.MustCompile(`^-?(0|[1-9][0-9]{0,29})(\.[0-9]{1,8})?$`)

// Aggregate by the actual venue and instrument across all routed families.
// Internal commission markups are not exchange charges.
func (c *counterClose) prepare(day string) error {
	c.expected = map[[8]string][]string{}
	var keys [][8]string
	cash := map[[8]string]string{}
	for _, b := range c.books {
		if b.External != c.External || b.Vendor != c.Vendor || b.Broker != c.Broker {
			c.Issue = "柜台身份不一致，请核对原始归属"
			return nil
		}
		if b.Bill == nil {
			c.Issue = "存在未核验的账簿"
			return nil
		}
		key := [8]string{day, c.Code, c.Vendor, c.Broker, c.External, b.Market, b.Contract, b.Currency}
		total := key
		total[5], total[6] = "TOTAL", "-"
		delta := closeAdd(b.Bill.HoldingPnL, b.Bill.ClosePnL)
		delta = closeAdd(delta, negateAmount(b.Bill.ExchangeCost))
		cash[total] = closeAdd(cash[total], delta)
		v := c.expected[key]
		if v == nil {
			keys = append(keys, key)
			v = make([]string, 4)
			c.expected[key] = v
		}
		for i, n := range []string{b.Bill.ClosingLots, b.Bill.HoldingPnL, b.Bill.ClosePnL, b.Bill.ExchangeCost} {
			v[i] = closeAdd(v[i], n)
		}
	}
	for k, delta := range cash {
		keys = append(keys, k)
		c.expected[k] = []string{delta}
	}
	sort.Slice(keys, func(i, j int) bool { return slices.Compare(keys[i][:], keys[j][:]) < 0 })
	var buf strings.Builder
	w := csv.NewWriter(&buf)
	_ = w.Write(clearingColumns)
	for _, k := range keys {
		_ = w.Write(append(k[:], make([]string, 7)...))
	}
	w.Flush()
	c.Template = buf.String()
	var err error
	c.Snapshot, err = fundDigest(day, c.books)
	return err
}
func negateAmount(s string) string {
	if strings.HasPrefix(s, "-") {
		return s[1:]
	}
	return "-" + s
}
func (c *counterClose) compare(raw string) error {
	r := csv.NewReader(strings.NewReader(strings.TrimPrefix(raw, "\ufeff")))
	r.FieldsPerRecord = len(clearingColumns)
	header, err := r.Read()
	if err != nil || !slices.Equal(header, clearingColumns) {
		return rollIssue{400, "请使用当前柜台结算模板"}
	}
	seen := map[[8]string]bool{}
	c.Differences = []string{}
	for range c.expected {
		row, e := r.Read()
		if e != nil {
			return rollIssue{400, "缺少合约或列数不正确"}
		}
		key := [8]string(row[:8])
		want, ok := c.expected[key]
		if !ok || seen[key] {
			return rollIssue{400, "日期、柜台身份或合约不符，或存在重复行"}
		}
		seen[key] = true
		// For each currency compare the independent broker balance movement
		// net of transfers. Do not substitute customer balances for broker cash.
		if len(want) == 1 {
			if !slices.Equal(row[8:12], []string{"", "", "", ""}) {
				return rollIssue{400, "汇总行只填写期初、净入金和期末"}
			}
			for _, x := range row[12:] {
				if !clearingNumber.MatchString(x) {
					return rollIssue{400, "缺少柜台资金数据或格式错误"}
				}
			}
			actual := closeAdd(closeAdd(row[14], negateAmount(row[12])), negateAmount(row[13]))
			if rateNumber(actual).Cmp(rateNumber(want[0])) != 0 {
				c.Differences = append(c.Differences, key[7]+" 扣除净入金后的资金变动，内部 "+want[0]+"，柜台 "+actual)
			}
			continue
		}
		if !slices.Equal(row[12:], []string{"", "", ""}) {
			return rollIssue{400, "合约行不得填写柜台资金汇总"}
		}
		for i, x := range row[8:12] {
			if !clearingNumber.MatchString(x) || i == 0 && strings.Contains(x, ".") {
				return rollIssue{400, "请核对结存手数与金额"}
			}
			if rateNumber(x).Cmp(rateNumber(want[i])) != 0 {
				c.Differences = append(c.Differences, key[5]+" "+key[6]+" "+key[7]+" "+[]string{"结存手数", "持仓盈亏", "平仓盈亏", "交易所费用"}[i]+"，内部 "+want[i]+"，柜台 "+x)
			}
		}
	}
	if _, e := r.Read(); e != io.EOF {
		return rollIssue{400, "账单有多余或无效的行"}
	}
	return nil
}
func (c *counterClose) record(ctx context.Context, tx pgx.Tx, in closeAction, user string) error {
	if c.Snapshot == "" || c.Snapshot != in.Snapshot || c.ID != in.Previous {
		return dailyError("账单、结算版本或回执已变化，请刷新")
	}
	if in.Action == "confirm" {
		if c.Stale || c.ID == "" || len(c.Differences) != 0 || c.Reviewer != "" || in.CSV != "" {
			return dailyError("仅可复核当前版本的无差异账单")
		}
		if c.Author == user {
			return rollIssue{403, "录入人不能复核自己的账单"}
		}
		c.Reviewer = user
	} else {
		if err := c.compare(in.CSV); err != nil {
			return err
		}
		c.Author, c.CSV, c.Reviewer, c.Stale = user, in.CSV, "", false
	}
	c.Reason = in.Reason
	evidence := map[string]any{"books": c.books, "csv": c.CSV, "differences": c.Differences}
	err := tx.QueryRow(ctx, `INSERT INTO manager_close_checks(day,counter,previous,snapshot,evidence,author,reviewer,reason)
 VALUES($1::date,$2,$3,$4,$5,$6,$7,$8) RETURNING id::text`, in.Day, c.Code, c.ID, c.Snapshot, evidence, c.Author, c.Reviewer, c.Reason).Scan(&c.ID)
	if err != nil {
		return err
	}
	return audit(ctx, tx, user, "柜台结算核对", c.Code, in.Reason, nil, map[string]string{"action": in.Action, "day": in.Day, "id": c.ID, "snapshot": c.Snapshot})
}

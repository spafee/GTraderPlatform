package main

import (
	"context"
	"encoding/csv"
	"errors"
	"fmt"
	"io"
	"math/big"
	"regexp"
	"slices"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
)

type reconcileIssue struct {
	status  int
	message string
}

func (e reconcileIssue) Error() string { return e.message }
func reconcileBad(s string) error      { return reconcileIssue{400, s} }

var reconcileFields = []string{"balance", "equity", "margin", "frozenMargin", "frozenFee", "held", "available", "fee"}
var reconcileDecimal = regexp.MustCompile(`^-?(0|[1-9][0-9]{0,14})(\.[0-9]{1,8})?$`)

type reconcileDifference struct {
	Currency string            `json:"currency"`
	External map[string]string `json:"external"`
	Delta    map[string]string `json:"delta"`
	Class    string            `json:"class"`
}
type reconcileSnapshot struct {
	Book   reconcileView         `json:"book"`
	Source string                `json:"source"`
	Items  []reconcileDifference `json:"items"`
	Issues int                   `json:"issues"`
}

// Manual entry and CSV imports use the same strict scope, cutoff, currency
// precision and decimal validation. Blank cells are unknown, never zero.
func compareStatement(ctx context.Context, tx pgx.Tx, v reconcileView, source, raw string) (reconcileSnapshot, error) {
	snap := reconcileSnapshot{Book: v, Source: source}
	if v.Unavailable != "" {
		return snap, reconcileIssue{409, v.Unavailable}
	}
	if v.Split != nil {
		if source != "split" || raw != "" {
			return snap, reconcileBad("关联账户必须使用柜台分账，不能手工覆盖")
		}
		var buf strings.Builder
		w := csv.NewWriter(&buf)
		w.Write(append([]string{"day", "cutoff", "counter", "external", "currency"}, reconcileFields...))
		for _, item := range v.Items {
			row := []string{v.Day, v.Cutoff, v.Counter, v.External, item.Currency}
			for _, key := range reconcileFields {
				row = append(row, v.Split[item.Currency][key])
			}
			w.Write(row)
		}
		w.Flush()
		raw = buf.String()
	} else if source != "csv" && source != "manual" {
		return snap, reconcileBad("请选择文件或手工录入")
	}
	reader := csv.NewReader(strings.NewReader(strings.TrimPrefix(raw, "\uFEFF")))
	header := append([]string{"day", "cutoff", "counter", "external", "currency"}, reconcileFields...)
	cols, err := reader.Read()
	if err != nil || !slices.Equal(cols, header) {
		return snap, reconcileBad("请使用指定的 UTF-8 CSV 表头，保留列顺序")
	}
	at, err := time.Parse(time.RFC3339Nano, v.Cutoff)
	if err != nil {
		return snap, err
	}
	seen := map[string]bool{}
	internal := map[string]map[string]string{}
	for _, row := range v.Items {
		internal[row.Currency] = row.Fields
	}
	for n := 2; ; n++ {
		row, err := reader.Read()
		if err == io.EOF {
			break
		}
		if err != nil {
			return snap, reconcileBad(fmt.Sprintf("第 %d 条记录列数或格式错误", n))
		}
		if n > 101 {
			return snap, reconcileBad("每次最多 100 个币种")
		}
		observed, err := time.Parse(time.RFC3339Nano, row[1])
		if err != nil || !at.Equal(observed) || row[0] != v.Day {
			return snap, reconcileIssue{409, "外部交易日或截止时刻与内部账面不一致，请更新资料"}
		}
		if row[2] != v.Counter || row[3] != v.External {
			return snap, reconcileBad("柜台与外部账号须与当前账户唯一绑定完全一致")
		}
		code := row[4]
		if !opsCurrency.MatchString(code) || seen[code] {
			return snap, reconcileBad("请使用唯一的三位大写币种代码")
		}
		seen[code] = true
		digits, rounding, err := currencyRule(ctx, tx, code)
		if errors.Is(err, errCurrencyRule) {
			return snap, reconcileBad(code + " 缺少币种结算规则")
		}
		if err != nil {
			return snap, err
		}
		d := reconcileDifference{Currency: code, Class: "matched", External: map[string]string{}, Delta: map[string]string{}}
		for i, key := range reconcileFields {
			val := strings.TrimSpace(row[5+i])
			if val == "" {
				if d.Class == "matched" {
					d.Class = "incomplete"
				}
				continue
			}
			_, fraction, _ := strings.Cut(val, ".")
			if !reconcileDecimal.MatchString(val) || len(fraction) > digits {
				return snap, reconcileBad(fmt.Sprintf("%s 的 %s 金额或精度无效", code, key))
			}
			d.External[key] = val
			if internal[code] == nil {
				continue
			}
			diff := new(big.Rat).Sub(reconcileNumber(internal[code][key]), reconcileNumber(val))
			if diff.Sign() != 0 {
				d.Class = "difference"
			}
			d.Delta[key], err = moneyText(diff, digits, rounding)
			if err != nil {
				return snap, err
			}
		}
		if internal[code] == nil {
			d.Class = "missingInternal"
		}
		snap.Items = append(snap.Items, d)
	}
	if len(seen) == 0 {
		return snap, reconcileBad("对账单至少需要一行外部资料")
	}
	for _, row := range v.Items {
		if !seen[row.Currency] {
			snap.Items = append(snap.Items, reconcileDifference{Currency: row.Currency, Class: "missingExternal"})
		}
	}
	slices.SortFunc(snap.Items, func(a, b reconcileDifference) int { return strings.Compare(a.Currency, b.Currency) })
	for _, row := range snap.Items {
		if row.Class != "matched" {
			snap.Issues++
		}
	}
	return snap, nil
}

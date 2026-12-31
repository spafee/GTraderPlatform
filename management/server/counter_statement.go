package main

import (
	"context"
	"encoding/csv"
	"encoding/json"
	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"math/big"
	"slices"
	"strings"
)

type counterMember struct{ Account, Master, Currency, Day, Cut string }
type statementBasis struct {
	Version int64
	Members []counterMember
}
type counterTemplate struct {
	Header   string          `json:"header"`
	Details  []counterFact   `json:"details"`
	Basis    json.RawMessage `json:"basis"`
	Previous string          `json:"previous"`
	Template string          `json:"template"`
	Totals   json.RawMessage `json:"totals"`
	Splits   json.RawMessage `json:"splits"`
	Current  bool            `json:"current"`
	Day      string          `json:"day"`
}

func loadCounterTemplate(ctx context.Context, tx pgx.Tx, code string) (out counterTemplate, err error) {
	out.Header = detailHeader
	var external string
	err = tx.QueryRow(ctx, `SELECT c.external,b.basis,coalesce(s.id::text,''),s.totals,s.splits,coalesce(s.basis=b.basis AND s.day=$2::date,false),coalesce(s.day::text,''),s.details
 FROM manager_counter_accounts c JOIN manager_counter_basis b USING(code)
 LEFT JOIN LATERAL(SELECT * FROM manager_counter_statements WHERE counter=c.code ORDER BY id DESC LIMIT 1) s ON true
 WHERE c.code=$1`, code, tradeDay).Scan(&external, &out.Basis, &out.Previous, &out.Totals, &out.Splits, &out.Current, &out.Day, &out.Details)
	if err != nil {
		return
	}
	var basis statementBasis
	if err = json.Unmarshal(out.Basis, &basis); err != nil {
		return
	}
	var buf strings.Builder
	w := csv.NewWriter(&buf)
	w.Write(append([]string{"counter", "external", "day", "account", "currency", "cutoff"}, reconcileFields...))
	currencies := map[string]bool{}
	for _, m := range basis.Members {
		if m.Day != tradeDay || m.Currency == "" {
			return out, nil
		}
		if !currencies[m.Currency] {
			w.Write(append([]string{code, external, tradeDay, "TOTAL", m.Currency, "-"}, make([]string, len(reconcileFields))...))
			currencies[m.Currency] = true
		}
		w.Write(append([]string{code, external, m.Day, m.Account, m.Currency, m.Cut}, make([]string, len(reconcileFields))...))
	}
	w.Flush()
	if len(currencies) > 0 {
		out.Template = buf.String()
	}
	return out, w.Error()
}

func (a accounts) counterTemplate(c *gin.Context) {
	ctx := c.Request.Context()
	var out counterTemplate
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		var e error
		out, e = loadCounterTemplate(ctx, tx, c.Query("code"))
		return e
	})
	accountResult(c, err, out)
}

type moneyFields map[string]string
type counterTotals map[string]moneyFields
type splitBooks map[string]counterTotals

// Every account and currency must be explicitly represented, including zeros.
// Never allocate by a ratio or infer a missing field from the internal ledger.
func validateSplits(ctx context.Context, tx pgx.Tx, template, raw string) (counterTotals, splitBooks, error) {
	rows, err := csv.NewReader(strings.NewReader(strings.TrimPrefix(raw, "\uFEFF"))).ReadAll()
	expected, _ := csv.NewReader(strings.NewReader(template)).ReadAll()
	if err != nil || len(rows) < 3 || len(rows) != len(expected) || !slices.Equal(rows[0], expected[0]) {
		return nil, nil, accountError("请按最新模板完整录入总账及分账，保留表头和行序")
	}
	totals := counterTotals{}
	splits := splitBooks{}
	sums := map[string][]big.Rat{}
	precision := map[string]int{}
	for i, row := range rows[1:] {
		if !slices.Equal(row[:6], expected[i+1][:6]) {
			return nil, nil, accountError("柜台、业务日、户号、币种或截止与模板不符")
		}
		id, ccy := row[3], row[4]
		if id == "TOTAL" {
			digits, _, e := currencyRule(ctx, tx, ccy)
			if e != nil {
				return nil, nil, accountError("请先维护币种精度")
			}
			precision[ccy] = digits
			sums[ccy] = make([]big.Rat, len(reconcileFields))
		}
		fields := moneyFields{}
		for j, key := range reconcileFields {
			val := row[6+j]
			_, frac, _ := strings.Cut(val, ".")
			if !reconcileDecimal.MatchString(val) || len(frac) > precision[ccy] {
				return nil, nil, accountError("金额缺失、格式或币种精度无效")
			}
			n := reconcileNumber(val)
			if n.Sign() < 0 && (key == "margin" || key == "held" || key == "frozenFee" || key == "frozenMargin") {
				return nil, nil, accountError("保证金与冻结占用不能为负")
			}
			if id != "TOTAL" {
				sums[ccy][j].Add(&sums[ccy][j], n)
			}
			fields[key] = val
		}
		free := reconcileNumber(fields["equity"])
		for _, key := range []string{"margin", "held", "frozenFee", "frozenMargin"} {
			free.Sub(free, reconcileNumber(fields[key]))
		}
		if free.Cmp(reconcileNumber(fields["available"])) != 0 {
			return nil, nil, accountError("可用资金与权益及占用不符")
		}
		if id == "TOTAL" {
			totals[ccy] = fields
		} else {
			if splits[id] == nil {
				splits[id] = counterTotals{}
			}
			splits[id][ccy] = fields
		}
	}
	for ccy, sum := range sums {
		for j, key := range reconcileFields {
			if sum[j].Cmp(reconcileNumber(totals[ccy][key])) != 0 {
				return nil, nil, accountError(ccy + " 的分账合计与柜台总账不一致")
			}
		}
	}
	return totals, splits, nil
}

func (a accounts) statement(c *gin.Context) {
	var in struct {
		Code, Previous, Reason, CSV, Details string
		Basis                                json.RawMessage
	}
	if !readBody(c, &in) {
		return
	}
	if !validText(strings.TrimSpace(in.Reason), 200) || len(in.Basis) == 0 {
		fail(c, 400, "请填写原因并刷新柜台账单")
		return
	}
	ctx := c.Request.Context()
	var id string
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		if _, err := tx.Exec(ctx, "SELECT code FROM manager_counter_accounts WHERE code=$1 FOR UPDATE", in.Code); err != nil {
			return err
		}
		latest, err := loadCounterTemplate(ctx, tx, in.Code)
		if err != nil {
			return err
		}
		var same bool
		if err = tx.QueryRow(ctx, "SELECT $1::jsonb=$2::jsonb", in.Basis, latest.Basis).Scan(&same); err != nil {
			return err
		}
		if !same || latest.Previous != in.Previous || latest.Template == "" {
			return errVersion
		}
		totals, splits, err := validateSplits(ctx, tx, latest.Template, in.CSV)
		if err != nil {
			return err
		}
		details, err := parseDetails(ctx, tx, in.Code, in.Details)
		if err != nil {
			return err
		}
		if err = tx.QueryRow(ctx, `INSERT INTO manager_counter_statements(counter,day,basis,totals,splits,author,reason,details)
    VALUES($1,$2::date,$3,$4,$5,$6,$7,$8) RETURNING id::text`, in.Code, tradeDay, latest.Basis, totals, splits, actor(c).Username, in.Reason, details).Scan(&id); err != nil {
			return err
		}
		return audit(ctx, tx, actor(c).Username, "登记柜台分账", in.Code, in.Reason, in.Previous, id)
	})
	accountResult(c, err, gin.H{"id": id})
}

// Every contributing counter must have a current statement. Its author
// cannot approve the resulting reconciliation, even via another preparer.
func (v *reconcileView) splitBook(ctx context.Context, tx pgx.Tx) error {
	var required int
	if err := tx.QueryRow(ctx, "SELECT count(*) FROM manager_counter_members WHERE id=$1", v.Account).Scan(&required); err != nil {
		return err
	}
	if required == 0 {
		return nil
	}
	v.Counter = "SPLIT"
	v.External = v.Account
	v.Unavailable = "请先补齐所有关联柜台当日分账，账户或账面变更后需重新核对"
	rows, err := tx.Query(ctx, `SELECT id::text,splits->$1::text,author FROM manager_counter_current WHERE account_id=$1 AND day=$2::date ORDER BY id`, v.Account, v.Day)
	if err != nil {
		return err
	}
	defer rows.Close()
	sums := map[string]map[string]*big.Rat{}
	for rows.Next() {
		var id, author string
		var part counterTotals
		if err = rows.Scan(&id, &part, &author); err != nil {
			return err
		}
		v.Statements = append(v.Statements, id)
		v.Authors = append(v.Authors, author)
		for ccy, fields := range part {
			if sums[ccy] == nil {
				sums[ccy] = map[string]*big.Rat{}
			}
			for _, k := range reconcileFields {
				n := reconcileNumber(fields[k])
				if n == nil {
					return reconcileBad("柜台分账科目缺失")
				}
				if sums[ccy][k] == nil {
					sums[ccy][k] = new(big.Rat)
				}
				sums[ccy][k].Add(sums[ccy][k], n)
			}
		}
	}
	if err = rows.Err(); err != nil {
		return err
	}
	if len(v.Statements) != required {
		return nil
	}
	v.Split = counterTotals{}
	for ccy, values := range sums {
		digits, round, err := currencyRule(ctx, tx, ccy)
		if err != nil {
			return err
		}
		fields := moneyFields{}
		for k, n := range values {
			if fields[k], err = moneyText(n, digits, round); err != nil {
				return err
			}
		}
		v.Split[ccy] = fields
	}
	v.Unavailable = ""
	return nil
}

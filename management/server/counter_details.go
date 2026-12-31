package main

import (
	"context"
	"encoding/csv"
	"slices"
	"strconv"
	"strings"

	"github.com/jackc/pgx/v5"
)

const detailHeader = "counter,external,day,account,market,contract,kind,reference,side,quantity,price"

type counterFact struct {
	Account   string `json:"account"`
	Market    string `json:"market"`
	Contract  string `json:"contract"`
	Kind      string `json:"kind"`
	Reference string `json:"reference"`
	Side      string `json:"side"`
	Quantity  string `json:"quantity"`
	Price     string `json:"price"`
}

// Optional offline evidence. Do not project these rows into an internal ledger.
func parseDetails(ctx context.Context, tx pgx.Tx, code, raw string) ([]counterFact, error) {
	if raw == "" {
		return nil, nil
	}
	rows, err := csv.NewReader(strings.NewReader(strings.TrimPrefix(raw, "\uFEFF"))).ReadAll()
	if err != nil || len(rows) < 2 || len(rows) > 5001 || !slices.Equal(rows[0], strings.Split(detailHeader, ",")) {
		return nil, accountError("请使用明细模板，最多 5000 行")
	}
	var external string
	if err = tx.QueryRow(ctx, "SELECT external FROM manager_counter_accounts WHERE code=$1", code).Scan(&external); err != nil {
		return nil, err
	}
	perms, err := tx.Query(ctx, `SELECT m.id,r.market FROM manager_counter_members m JOIN manager_account_routes r USING(master,counter) WHERE m.counter=$1`, code)
	if err != nil {
		return nil, err
	}
	allowed := map[[2]string]bool{}
	for perms.Next() {
		var id, market string
		if e := perms.Scan(&id, &market); e != nil {
			perms.Close()
			return nil, e
		}
		allowed[[2]string{id, market}] = true
	}
	perms.Close()
	if err := perms.Err(); err != nil {
		return nil, err
	}
	contracts := map[string]string{}
	names := []string{}
	for _, row := range rows[1:] {
		names = append(names, row[5])
	}
	instruments, err := tx.Query(ctx, `SELECT c.code,p.market FROM manager_ops_contract c JOIN manager_ops_product p ON p.code=c.product WHERE c.code=ANY($1)`, names)
	if err != nil {
		return nil, err
	}
	defer instruments.Close()
	for instruments.Next() {
		var name, market string
		if e := instruments.Scan(&name, &market); e != nil {
			return nil, e
		}
		contracts[name] = market
	}
	if e := instruments.Err(); e != nil {
		return nil, e
	}
	facts := make([]counterFact, 0, len(rows)-1)
	seen := map[[3]string]bool{}
	type positionKey struct{ contract, side string }
	positions := map[positionKey]int64{}
	unique := map[struct {
		id  string
		key positionKey
	}]bool{}
	for _, row := range rows[1:] {
		f := counterFact{row[3], row[4], row[5], row[6], row[7], row[8], row[9], row[10]}
		q, e := strconv.ParseInt(f.Quantity, 10, 32)
		if row[0] != code || row[1] != external || row[2] != tradeDay || f.Market == "" || contracts[f.Contract] != f.Market ||
			(f.Account != "TOTAL" && !allowed[[2]string{f.Account, f.Market}]) || e != nil || q <= 0 || strconv.FormatInt(q, 10) != f.Quantity || !reconcileDecimal.MatchString(f.Price) || reconcileNumber(f.Price).Sign() <= 0 {
			return nil, accountError("请核对柜台、账号、交易日、路由、合约、正整数手数和价格")
		}
		switch f.Kind {
		case "持仓":
			k := positionKey{f.Contract, f.Side}
			u := struct {
				id  string
				key positionKey
			}{f.Account, k}
			if f.Side != "多" && f.Side != "空" || unique[u] || f.Reference != "-" {
				return nil, accountError("每户每合约分多空各一行，持仓编号填 -")
			}
			unique[u] = true
			if f.Account == "TOTAL" {
				q = -q
			}
			positions[k] += q
		case "委托", "成交":
			key := [3]string{f.Kind, f.Market, f.Reference}
			if f.Account == "TOTAL" || !externalAccountCode.MatchString(f.Reference) || seen[key] || f.Side != "买" && f.Side != "卖" {
				return nil, accountError("请填写唯一的委托或成交编号、买卖方向与归属账户")
			}
			seen[key] = true
		default:
			return nil, accountError("明细类别须为持仓、委托或成交")
		}
		facts = append(facts, f)
	}
	for _, v := range positions {
		if v != 0 {
			return nil, accountError("分合约、方向的持仓合计与柜台不符")
		}
	}
	return facts, nil
}

// Count a statement once per counter, regardless of how many members and
// markets share it. Missing internal positions cannot attest zero exposure.
const familySQL = `WITH members AS (
 SELECT id FROM manager_accounts WHERE (id=$1 OR parent_id=$1) AND status<>'已销户'
 ), balances AS (
 SELECT day,currency,count(*) AS books,sum(equity)::text AS equity,sum(available)::text AS available,
 sum(margin)::text AS margin,sum(fee)::text AS fee,sum(pnl)::text AS pnl
 FROM manager_fund_balances JOIN members ON account_id=id GROUP BY day,currency
 ), inputs AS (
 SELECT DISTINCT r.counter,s.details FROM manager_account_routes r
 LEFT JOIN manager_counter_current c ON c.counter=r.counter AND c.account_id=r.master AND c.day=$2::date
 LEFT JOIN manager_counter_statements s ON s.id=c.id WHERE r.master=$1
 ), external AS (
 SELECT f.market,f.contract,f.side,sum(f.quantity)::text AS quantity
 FROM inputs i CROSS JOIN LATERAL jsonb_to_recordset(coalesce(i.details,'[]')) AS f(account text,market text,contract text,side text,quantity bigint,kind text)
 JOIN members m ON m.id=f.account WHERE f.kind='持仓' GROUP BY 1,2,3
 ), internal AS (
 SELECT market,contract,side,sum(quantity)::text AS internal FROM manager_trade_positions p JOIN members m ON m.id=p.account_id
 WHERE day=$2::date AND source='platform' GROUP BY 1,2,3
 ), positions AS (SELECT * FROM external FULL JOIN internal USING(market,contract,side))
 SELECT jsonb_build_object('count',(SELECT count(*) FROM members),'balances',coalesce((SELECT jsonb_agg(to_jsonb(b) ORDER BY day,currency) FROM balances b),'[]'),
 'positions',coalesce((SELECT jsonb_agg(to_jsonb(p) ORDER BY market,contract,side) FROM positions p),'[]'),
 'missing',(SELECT count(*) FROM inputs WHERE details IS NULL OR NOT jsonb_path_exists(details,'$[*] ? (@.kind == "持仓")')))
 FROM manager_accounts WHERE id=$1 AND level='主账户' AND status<>'已销户'`

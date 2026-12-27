package main

import (
	"context"
	"errors"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

func registerLedger(r *gin.RouterGroup, a accounts) {
	g := r.Group("/ledger", require("accounts.read"), require("funds.read"))
	g.GET("", a.ledger)
	g.GET("/export", require("funds.export"), a.ledger)
}

type ledgerQuery struct {
	From     string `json:"from"`
	Until    string `json:"until"`
	Account  string `json:"account"`
	Group    string `json:"group"`
	Currency string `json:"currency"`
	Kind     string `json:"kind"`
	Event    string `json:"event"`
	Request  string `json:"request"`
	By       string `json:"by"`
	Cursor   string `json:"cursor"`
	Revision string `json:"revision"`
}
type ledgerMovement struct {
	ID              string    `json:"id"`
	Request         string    `json:"request"`
	At              time.Time `json:"at"`
	Day             string    `json:"day"`
	Kind            string    `json:"kind"`
	Event           string    `json:"event"`
	Account         string    `json:"account"`
	Currency        string    `json:"currency"`
	Peer            string    `json:"peer"`
	PeerCurrency    string    `json:"peerCurrency"`
	Delta           string    `json:"delta"`
	HeldDelta       string    `json:"heldDelta"`
	FeeDelta        string    `json:"feeDelta"`
	BalanceBefore   string    `json:"balanceBefore"`
	BalanceAfter    string    `json:"balanceAfter"`
	EquityBefore    string    `json:"equityBefore"`
	EquityAfter     string    `json:"equityAfter"`
	HeldBefore      string    `json:"heldBefore"`
	HeldAfter       string    `json:"heldAfter"`
	AvailableBefore string    `json:"availableBefore"`
	AvailableAfter  string    `json:"availableAfter"`
	Actor           string    `json:"actor"`
	Applicant       string    `json:"applicant"`
	Reason          string    `json:"reason"`
	Original        string    `json:"original"`
	ClientID        string    `json:"clientId"`
}
type ledgerTotal struct {
	Currency string `json:"currency"`
	Key      string `json:"key"`
	Count    int64  `json:"count"`
	Income   string `json:"income"`
	Outflow  string `json:"outflow"`
	Net      string `json:"net"`
	Frozen   string `json:"frozen"`
	Fee      string `json:"fee"`
}
type ledgerResponse struct {
	Revision   string           `json:"revision"`
	Next       string           `json:"next"`
	Total      int64            `json:"total"`
	Items      []ledgerMovement `json:"items"`
	Totals     []ledgerTotal    `json:"totals"`
	Breakdown  []ledgerTotal    `json:"breakdown"`
	MoreGroups bool             `json:"moreGroups"`
}

var ledgerKinds = map[string]string{"deposit": "入金", "withdraw": "出金", "transfer": "内部转账", "allocation": "主子划拨", "convert": "换汇", "adjust": "人工调整", "fee": "费用补扣", "correction": "差错更正", "reversal": "冲正"}
var ledgerEvents = map[string]string{"hold": "冻结", "release": "释放", "post": "过账"}
var ledgerDimensions = map[string]string{"kind": "l.kind", "event": "l.event", "day": "to_char(l.day,'YYYY-MM-DD')", "account": "l.account_id", "group": "a.group_name"}

func ledgerNumber(id string) bool {
	if id == "" {
		return true
	}
	n, err := strconv.ParseInt(id, 10, 64)
	return err == nil && n > 0 && strconv.FormatInt(n, 10) == id
}
func parseLedger(c *gin.Context, export bool) (ledgerQuery, bool) {
	q := ledgerQuery{From: c.Query("from"), Until: c.Query("until"), Account: c.Query("account"), Group: c.Query("group"), Currency: c.Query("currency"), Kind: c.Query("kind"), Event: c.Query("event"), Request: c.Query("request"), By: c.DefaultQuery("by", "kind"), Cursor: c.Query("cursor"), Revision: c.Query("revision")}
	for _, v := range c.Request.URL.Query() {
		if len(v) != 1 {
			return q, false
		}
	}
	return q, (q.From == "" || opsDate(q.From)) && (q.Until == "" || opsDate(q.Until) && q.From <= q.Until) &&
		(q.Account == "" || idPattern.MatchString(q.Account)) && (q.Group == "" || validText(q.Group, 40)) && (q.Currency == "" || opsCurrency.MatchString(q.Currency)) &&
		(q.Kind == "" || ledgerKinds[q.Kind] != "") && (q.Event == "" || ledgerEvents[q.Event] != "") && ledgerDimensions[q.By] != "" &&
		ledgerNumber(q.Request) && ledgerNumber(q.Cursor) && (!export || q.Cursor == "") && len(q.Revision) <= 128 && (!(export || q.Cursor != "") || q.Revision != "")
}

// Excluding an inaccessible counterpart from totals as well as rows prevents
// inferring a hidden debit, its currency or the existence of a transfer.
const ledgerAllowed = `WITH visible AS MATERIALIZED (SELECT id,group_name FROM manager_accounts WHERE ` + accountScopeSQL + `) `
const ledgerFrom = ` FROM manager_fund_ledger l JOIN visible a ON a.id=l.account_id
 WHERE (l.peer_id='' OR l.peer_id IN(SELECT id FROM visible))
 AND ($4::text='' OR l.day>=nullif($4,'')::date) AND ($5::text='' OR l.day<=nullif($5,'')::date)
 AND ($6::text='' OR l.account_id=$6) AND ($7::text='' OR a.group_name=$7)
 AND ($8::text='' OR l.currency=$8) AND ($9::text='' OR l.kind=$9)
 AND ($10::text='' OR l.event=$10) AND ($11::text='' OR l.request_id=nullif($11,'')::bigint)`
const ledgerSums = `,count(*),sum(greatest(0,l.delta))::text,sum(greatest(0,-l.delta))::text,
 sum(l.delta)::text,sum(l.held_delta)::text,sum(l.fee_delta)::text`
const ledgerRows = ` SELECT l.id::text,l.request_id::text,l.at,to_char(l.day,'YYYY-MM-DD'),l.kind,l.event,l.account_id,l.currency,l.peer_id,l.peer_currency,
 l.delta::text,l.held_delta::text,l.fee_delta::text,l.balance_before::text,l.balance_after::text,l.equity_before::text,l.equity_after::text,
 l.held_before::text,l.held_after::text,l.available_before::text,l.available_after::text,l.actor,r.applicant,r.reason,coalesce(r.original_id::text,''),r.client_id
 FROM selected l JOIN manager_fund_requests r ON r.id=l.request_id ORDER BY l.id DESC`

var errLedgerStale = errors.New("流水或可见范围已变化，请刷新后重新核对")

const ledgerPageSize = 30
const ledgerExportMax = 10000

func (q ledgerQuery) read(ctx context.Context, tx pgx.Tx, p principal, export bool, out *ledgerResponse) error {
	args := append(p.scopeArgs(), q.From, q.Until, q.Account, q.Group, q.Currency, q.Kind, q.Event, q.Request)
	// The ledger is append-only. Count also catches an older sequence value
	// committed after a newer one. Scope/group changes invalidate a cursor.
	err := tx.QueryRow(ctx, ledgerAllowed+`SELECT count(*),concat(
 (SELECT encode(sha256(convert_to(jsonb_build_array(coalesce(jsonb_agg(jsonb_build_array(id,group_name) ORDER BY id),'[]'::jsonb),
    $4::text,$5::text,$6::text,$7::text,$8::text,$9::text,$10::text,$11::text)::text,'UTF8')),'hex') FROM visible),
 '-',count(*),'-',coalesce(max(l.id),0))`+ledgerFrom, args...).Scan(&out.Total, &out.Revision)
	if err != nil {
		return err
	}
	if q.Revision != "" && q.Revision != out.Revision {
		return errLedgerStale
	}
	if export && out.Total > ledgerExportMax {
		return nil
	}
	limit := ledgerPageSize + 1
	if export {
		limit = ledgerExportMax
	}
	rows, err := tx.Query(ctx, ledgerAllowed+`, selected AS (SELECT l.*`+ledgerFrom+`
 AND ($12::text='' OR l.id<nullif($12,'')::bigint) ORDER BY l.id DESC LIMIT $13)`+ledgerRows, append(args, q.Cursor, limit)...)
	if err != nil {
		return err
	}
	if out.Items, err = pgx.CollectRows(rows, pgx.RowToStructByPos[ledgerMovement]); err != nil {
		return err
	}
	for i := range out.Items {
		out.Items[i].Reason = auditText(out.Items[i].Reason)
	}
	if export {
		return nil
	}
	if len(out.Items) > ledgerPageSize {
		out.Items = out.Items[:ledgerPageSize]
		out.Next = out.Items[ledgerPageSize-1].ID
	}
	totals, err := tx.Query(ctx, ledgerAllowed+`SELECT l.currency,''::text`+ledgerSums+ledgerFrom+` GROUP BY l.currency ORDER BY l.currency`, args...)
	if err != nil {
		return err
	}
	if out.Totals, err = pgx.CollectRows(totals, pgx.RowToStructByPos[ledgerTotal]); err != nil {
		return err
	}
	groups, err := tx.Query(ctx, ledgerAllowed+`SELECT l.currency,`+ledgerDimensions[q.By]+ledgerSums+ledgerFrom+`
 GROUP BY 1,2 ORDER BY 3 DESC,1,2 LIMIT 51`, args...)
	if err != nil {
		return err
	}
	if out.Breakdown, err = pgx.CollectRows(groups, pgx.RowToStructByPos[ledgerTotal]); err != nil {
		return err
	}
	if len(out.Breakdown) > 50 {
		out.MoreGroups = true
		out.Breakdown = out.Breakdown[:50]
	}
	return nil
}

func (a accounts) ledger(c *gin.Context) {
	export := strings.HasSuffix(c.FullPath(), "/export")
	q, ok := parseLedger(c, export)
	if !ok {
		fail(c, 400, "请核对筛选条件和查询版本")
		return
	}
	ctx := c.Request.Context()
	var out ledgerResponse
	err := pgx.BeginTxFunc(ctx, a.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		return q.read(ctx, tx, actor(c), export, &out)
	})
	switch {
	case errors.Is(err, errLedgerStale):
		fail(c, 409, err.Error())
	case err != nil:
		internal(c, err)
	case !export:
		c.JSON(200, out)
	case out.Total > ledgerExportMax:
		fail(c, 400, "单次导出最多 10,000 条，请缩小查询范围")
	default:
		a.sendLedger(c, q, out)
	}
}

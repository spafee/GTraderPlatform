package main

import (
	"context"
	_ "embed"
	"errors"
	"strconv"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
	"gtrader/manager/internal/marketwire"
)

//go:embed revision.sql
var revisionSchema string

// Everything required for approval is fixed by the isolated calculator.
// Only the first tariff can change. Later days retain actual fills and rates.
type revisionPlan struct {
	Rows                    []revisionRow
	Days                    []marketwire.RevisionDay
	Runs                    []int64
	First                   dailyCard
	Previous                int64
	Next, Proposer, Settler string
}

const currentSQL = `SELECT coalesce(substring(d.evidence from '[|]adjustment=(-?[0-9]+)$'),'0'),d.day::text,d.version::text,d.card#>>'{View,mark}',d.card#>>'{View,version}',
 d.revision,o.account_id,o.contract,d.card#>>'{View,currency}',a.group_name,d.statement,d.published
 FROM manager_effective_days d JOIN manager_daily_owners o ON o.market=d.market
 JOIN manager_accounts a ON a.id=o.account_id WHERE d.market=$1 ORDER BY d.day DESC LIMIT 2048`

func revisionScope(ctx context.Context, tx pgx.Tx, q revisionInput) (string, error) {
	var account, group string
	err := tx.QueryRow(ctx, `SELECT a.id,a.group_name FROM manager_daily_owners o JOIN manager_accounts a ON o.account_id=a.id WHERE o.market=$1`, q.Market).Scan(&account, &group)
	if err != nil {
		return "", err
	}
	expected := map[string]string{"market": q.Market, "group": group, "account": account}[q.Scope]
	if expected == "" || expected != q.Target {
		return "", dailyError("账户、账户组与市场账簿不匹配")
	}
	return group, nil
}

func revisionStart(ctx context.Context, tx pgx.Tx, j revisionJob, old dailyCard) (dailyCard, error) {
	c := old
	var err error
	if j.Rates {
		s, e := loadRateSnapshot(ctx, tx, old.View.Account, old.View.Contract, j.Day)
		if e != nil {
			return c, pricingError(e)
		}
		if s.rateContract != old.Snapshot.rateContract || s.Digits != old.Terms.Digits || s.Rounding != old.Terms.Rounding {
			return c, dailyError("合约或币种单位已变化，禁止混用")
		}
		c, err = newDailyCard(s, old.View.FillPrice, old.Terms.TickCoefficient, old.Terms.TickScale, old.Terms.Opening)
		if err != nil {
			return c, pricingError(err)
		}
	}
	mark, revision := old.View.Mark, old.View.PriceRevision
	if j.Mark != "" {
		mark, revision = j.Mark, "更正申请 "+j.ID
		var bad bool
		if err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_ops_rule WHERE contract=$1 AND day=$2::date AND $3::text::numeric NOT BETWEEN lowerlimit AND upperlimit)`, old.View.Contract, j.Day, mark).Scan(&bad); err != nil {
			return c, err
		}
		if bad {
			return c, dailyError("更正价超出当日涨跌停范围")
		}
	}
	err = c.mark(mark, revision)
	if err == nil && (old.SettlementBasis || c.Terms.Numerator != old.Terms.Numerator || c.Terms.Denominator != old.Terms.Denominator) {
		// Reconstruct the original tariff identity even on a second correction.
		c, err = newDailyCard(c.Snapshot, c.View.FillPrice, c.Terms.TickCoefficient, c.Terms.TickScale, c.Terms.Opening)
		if err == nil {
			err = c.mark(mark, revision)
		}
		if err == nil {
			err = c.bindSettlementBasis()
		}
	}
	if err == nil && !c.Terms.ValidMarked() {
		return c, dailyError("更正价或计价单位超出交易端可核验范围")
	}
	return c, pricingError(err)
}

func verifyRevisionFills(original marketwire.Receipt, now marketwire.Settlement) error {
	a, ok := original.Settlement()
	if !ok || a.Adjustment != 0 || a.First != now.First || a.Through != now.Through || a.Segments != now.Segments ||
		a.Opened != now.Opened || a.CloseToday != now.CloseToday || a.CloseYesterday != now.CloseYesterday {
		return dailyError("更正后的开仓、平今或平昨明细偏离原结算成交")
	}
	return nil
}

func computeRevision(ctx context.Context, tx pgx.Tx, j revisionJob) (p revisionPlan, err error) {
	group, err := revisionScope(ctx, tx, j.revisionInput)
	if err != nil {
		return p, err
	}
	actual, err := physicalMarket(ctx, tx, j.Market)
	if err != nil {
		return p, err
	}
	adjustment, ok := revisionAdjustment(j.Adjustment)
	if !ok {
		return p, dailyError("持仓调整手数无效")
	}
	rows, err := tx.Query(ctx, `SELECT d.day::text,d.following::text,d.run,d.card,d.statement,d.evidence,d.version::text,d.revision,d.published,
 d.original->>'generation',d.original->>'proposer',d.original->>'settler',coalesce(i.response,'{}'::jsonb),
 EXISTS (SELECT FROM manager_daily_terms prev JOIN manager_revision_entries h ON h.run=prev.run
 WHERE prev.market=d.market AND prev.day<d.day AND h.evidence LIKE '%|adjustment=%')
 FROM manager_effective_days d LEFT JOIN manager_market_intents i ON i.run=d.run AND i.step='settle'
 WHERE d.market=$1 AND d.day>=$2::date ORDER BY d.day LIMIT 2049`, j.Market, j.Day)
	if err != nil {
		return p, err
	}
	defer rows.Close()
	var history []revisionSource
	for rows.Next() {
		var run int64
		var src revisionSource
		var rec, original marketwire.Receipt
		cur := &src.Current
		if err = rows.Scan(&cur.Day, &src.Next, &run, &src.Card, &cur.Statement, &rec.Evidence, &cur.Version, &cur.Revision, &cur.Published, &rec.Generation, &p.Proposer, &p.Settler, &original, &src.PriorRevised); err != nil {
			return p, err
		}
		if src.Card.Snapshot.Market != actual {
			return p, dailyError("结算单与交易市场不符")
		}
		rec.Current = src.Card.Terms
		var ok bool
		if src.Bill, ok = rec.Settlement(); !ok {
			return p, dailyError("原成交或结算证据不完整")
		}
		// The effective daily mark and opening can differ from the original
		// source. The independently confirmed execution offsets must agree.
		if original.Market != j.Market || original.Action != "settle" || original.Day != cur.Day ||
			original.Next != src.Next || original.Generation != rec.Generation ||
			!original.Current.SameInstrument(rec.Current) || original.Current.FillTicks != rec.Current.FillTicks ||
			!original.Confirms(original.Key) {
			return p, dailyError("原始结算回执与账簿不一致")
		}
		if err := verifyRevisionFills(original, src.Bill); err != nil {
			return p, err
		}
		cur.Adjustment = strconv.FormatInt(src.Bill.Adjustment, 10)
		v := src.Card.View
		cur.Group, cur.Account, cur.Contract, cur.Currency, cur.Mark, cur.RateVersion = group, v.Account, v.Contract, v.Currency, v.Mark, v.Version
		history = append(history, src)
		p.Runs = append(p.Runs, run)
	}
	if err = rows.Err(); err != nil {
		return p, err
	}
	if len(history) == 0 || history[0].Current.Day != j.Day {
		return p, dailyError("起始日尚无完整结算单")
	}
	if len(history) > marketwire.MaxRevisionDays {
		return p, dailyError("超出交易端可独立核验的 2048 个结算日")
	}
	if err = verifyRevisionOpening(ctx, tx, j.Market, history[0]); err != nil {
		return p, err
	}
	if err = tx.QueryRow(ctx, `SELECT coalesce(max(serial),0) FROM manager_revision_receipts WHERE market=$1`, j.Market).Scan(&p.Previous); err != nil {
		return p, err
	}
	p.First, err = revisionStart(ctx, tx, j, history[0].Card)
	if err != nil {
		return p, err
	}
	p.Rows, p.Days, err = reviseChain(history, p.First, adjustment)
	if err != nil {
		return p, err
	}
	p.Next = history[len(history)-1].Next
	for i := range p.Rows {
		p.Rows[i].After.Revision = strconv.FormatInt(p.Previous+1, 10)
	}
	return p, nil
}

// One repeatable-read transaction locks only an unsubmitted job. A crash here
// rolls back a pure computation. There is no owner command or market lock.
func calculatePending(ctx context.Context, db *pgxpool.Pool) error {
	// Bound one polling turn while draining independent plans in sequence.
	// A transaction owns exactly one job and never keeps a connection across
	// jobs, leaving the other pool slots available for ordinary settlements.
	for range 8 {
		found := false
		err := pgx.BeginTxFunc(ctx, db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
			var j revisionJob
			err := tx.QueryRow(ctx, `SELECT data FROM manager_revision_jobs WHERE state='computing' ORDER BY id LIMIT 1 FOR UPDATE SKIP LOCKED`).Scan(&j)
			if errors.Is(err, pgx.ErrNoRows) {
				return nil
			}
			if err != nil {
				return err
			}
			found = true
			return calculateJob(ctx, tx, j)
		})
		if err != nil || !found {
			return err
		}
	}
	return nil
}

func calculateJob(ctx context.Context, tx pgx.Tx, j revisionJob) error {
	before := j
	err := checkOperator(ctx, tx, j.Proposer, "settlement.correct")
	var p revisionPlan
	if err == nil {
		p, err = computeRevision(ctx, tx, j)
	}
	if err != nil {
		var issue rollIssue
		if errors.As(err, &issue) {
			j.Detail = issue.reason
		} else if errors.Is(err, pgx.ErrNoRows) {
			j.Detail = "账簿或基础资料缺失"
		} else {
			return err
		}
		j.State = "failed"
	} else {
		if _, err = tx.Exec(ctx, `INSERT INTO manager_revision_plans(job,payload) VALUES($1::text::bigint,$2)`, j.ID, p); err != nil {
			return err
		}
		tip := p.Rows[len(p.Rows)-1]
		j.Through, j.Prepared, j.State = tip.Day, !tip.Before.Published, "preview"
	}
	return saveRevision(ctx, tx, j.Proposer, "历史结算追溯试算", j.Reason, before, j)
}
func readRevisionPlan(ctx context.Context, tx pgx.Tx, id string) (p revisionPlan, err error) {
	err = tx.QueryRow(ctx, `SELECT payload FROM manager_revision_plans WHERE job=$1::text::bigint`, id).Scan(&p)
	if err == nil && (len(p.Rows) == 0 || len(p.Rows) != len(p.Days) || len(p.Rows) != len(p.Runs)) {
		err = dailyError("更正凭据不完整")
	}
	return
}

func saveRevision(ctx context.Context, tx pgx.Tx, actor, action, reason string, before, j revisionJob) error {
	var due *time.Time
	if j.Due != "" {
		v, err := time.Parse(time.RFC3339, j.Due)
		if err != nil {
			return err
		}
		due = &v
	}
	if (j.Prepared && (j.State == "pending" || before.State == "pending" || before.State == "approved" || before.State == "queued")) ||
		j.State == "running" || j.State == "applied" {
		if _, err := tx.Exec(ctx, "UPDATE manager_revision_epochs SET epoch=epoch+1 WHERE market=$1", j.Market); err != nil {
			return err
		}
	}
	tag, err := tx.Exec(ctx, `UPDATE manager_revision_jobs SET data=$2,state=$3,changed_at=clock_timestamp(),due=$4 WHERE id=$1::text::bigint AND state=$5`, j.ID, j, j.State, due, before.State)
	if err != nil {
		return err
	}
	if tag.RowsAffected() != 1 {
		return dailyError("更正申请已变化")
	}
	return audit(ctx, tx, actor, action, j.Market+"/"+j.Day+"/更正/"+j.ID, reason, before, j)
}

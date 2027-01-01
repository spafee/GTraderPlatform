package main

import (
	"context"
	"errors"
	"os"
	"strconv"
	"sync"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
	"gtrader/manager/internal/marketwire"
)

// The calculator cannot dispatch. Publication reads a sealed plan and stores
// its one unique intent before touching the private owner connection.
func revisionCommand(j revisionJob, p revisionPlan) marketwire.Request {
	last := p.Days[len(p.Days)-1]
	return marketwire.Request{Key: marketwire.Key{Market: j.Market, Day: j.Through, Next: p.Next, Version: j.ID,
		Action: "revise", RequireCarry: true, Nonce: j.Nonce, Current: last.Terms, Prepared: j.Prepared, Previous: p.Previous,
		Chain: marketwire.ChainID(p.Days), Expected: last.Bill.Evidence()}, Rows: p.Days}
}

func revisionDispatchable(ctx context.Context, tx pgx.Tx, j revisionJob, p revisionPlan) error {
	if j.Operator == j.Proposer || j.Operator == j.Reviewer || j.Proposer == j.Reviewer || j.Prepared && (p.Proposer == j.Reviewer || p.Settler == j.Reviewer) {
		return dailyError("更正职责未分离")
	}
	if err := checkOperator(ctx, tx, j.Proposer, "settlement.correct"); err != nil {
		return err
	}
	if err := checkOperator(ctx, tx, j.Reviewer, "review"); err != nil {
		return err
	}
	if err := checkOperator(ctx, tx, j.Operator, "settlement.republish", "platform.run"); err != nil {
		return err
	}
	return revisionBase(ctx, tx, j, p)
}

func claimRevision(ctx context.Context, tx pgx.Tx, id string, connected bool) (q marketwire.Request, err error) {
	j, err := lockedRevision(ctx, tx, id)
	if err != nil {
		return q, err
	}
	before := j
	if j.State == "running" {
		var stale bool
		if err = tx.QueryRow(ctx, `SELECT changed_at<clock_timestamp()-interval '30 seconds' FROM manager_revision_jobs WHERE id=$1::text::bigint`, id).Scan(&stale); err != nil || !stale {
			return q, err
		}
		j.State, j.Detail = "frozen", "上场结果未知，仅可查证原回执"
		return q, saveRevision(ctx, tx, j.Operator, "更正上场超时", j.Detail, before, j)
	}
	if j.State != "queued" || !connected {
		return q, nil
	}
	p, err := readRevisionPlan(ctx, tx, id)
	if err != nil {
		return q, err
	}
	if j.Nonce != "" {
		if j.LookupBy == "" {
			return q, dailyError("已有更正上场登记，禁止重发")
		}
		if err = checkOperator(ctx, tx, j.LookupBy, "settlement.republish", "platform.run"); err != nil {
			var issue rollIssue
			if !errors.As(err, &issue) {
				return q, err
			}
			j.State, j.Detail = "frozen", issue.reason
			return q, saveRevision(ctx, tx, j.LookupBy, "暂缓查证", j.Detail, before, j)
		}
		var key marketwire.Key
		if err = tx.QueryRow(ctx, `SELECT command FROM manager_revision_intents WHERE job=$1::text::bigint AND nonce=$2::text::uuid`, j.ID, j.Nonce).Scan(&key); err != nil {
			return q, err
		}
		q = revisionCommand(j, p)
		if key != q.Key {
			return q, dailyError("更正登记与原计划不一致")
		}
		q.Lookup = true
	} else {
		var due bool
		if err = tx.QueryRow(ctx, `SELECT (due IS NULL OR due<=clock_timestamp()) FROM manager_revision_jobs WHERE id=$1::text::bigint`, j.ID).Scan(&due); err != nil || !due {
			return q, err
		}
		if err = revisionDispatchable(ctx, tx, j, p); err != nil {
			var issue rollIssue
			if !errors.As(err, &issue) {
				return q, err
			}
			j.State, j.Detail = "stale", issue.reason
			return q, saveRevision(ctx, tx, j.Operator, "上场前核对未通过", j.Detail, before, j)
		}
		if err = tx.QueryRow(ctx, "SELECT gen_random_uuid()::text").Scan(&j.Nonce); err != nil {
			return q, err
		}
		q = revisionCommand(j, p)
		if !q.Valid() {
			j.Nonce, j.State, j.Detail = "", "stale", "更正凭据不符合交易端要求，请重新试算"
			return marketwire.Request{}, saveRevision(ctx, tx, j.Operator, "更正登记前校验失败", j.Detail, before, j)
		}
		if _, err = tx.Exec(ctx, `INSERT INTO manager_revision_intents(job,nonce,command) VALUES($1::text::bigint,$2::text::uuid,$3)`, id, j.Nonce, q.Key); err != nil {
			return q, err
		}
	}
	j.State, j.Detail = "running", ""
	user, op := j.Operator, "登记更正上场"
	if q.Lookup {
		user, op = j.LookupBy, "查证更正原回执"
	}
	return q, saveRevision(ctx, tx, user, op, "已登记", before, j)
}

func confirmRevision(ctx context.Context, tx pgx.Tx, q marketwire.Request, res marketwire.Receipt, unknown bool) error {
	j, err := lockedRevision(ctx, tx, q.Version)
	if err != nil {
		return err
	}
	if j.State != "running" || j.Nonce != q.Nonce {
		return dailyError("更正执行登记已变化")
	}
	before := j
	p, err := readRevisionPlan(ctx, tx, j.ID)
	if err != nil {
		return err
	}
	var key marketwire.Key
	if err = tx.QueryRow(ctx, `SELECT command FROM manager_revision_intents WHERE job=$1::text::bigint AND nonce=$2::text::uuid`, j.ID, j.Nonce).Scan(&key); err != nil {
		return err
	}
	user := j.Operator
	if q.Lookup {
		user = j.LookupBy
	}
	known := false
	matched := !unknown && revisionCommand(j, p).Key == key && key == q.Key
	if matched && p.Days[0].Delta != 0 && res.PositionConflict(q.Key) && res.Generation == strconv.FormatInt(p.Days[len(p.Days)-1].Bill.Through, 10) {
		j.State, j.Detail = "failed", "持仓调整与后续成交、在途委托或容量限制冲突，交易端未切换账簿。请核对后另行申请"
		j.ActiveDay, j.Fills = res.ActiveDay, res.Fills
		return saveRevision(ctx, tx, user, "交易端拒绝调整持仓", j.Detail, before, j)
	}
	if matched && res.Confirms(q.Key) {
		if err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_daily_terms WHERE market=$1 AND day>=$4::date AND (day=$2::date OR following=$2::date)
 AND basis#>>'{Next,Terms,Version}'=$3)`, j.Market, res.ActiveDay, res.ActiveVersion, j.Through).Scan(&known); err != nil {
			return err
		}
	}
	if !known {
		j.State, j.Detail = "frozen", "更正上场回执未知或不匹配，禁止重复执行"
		return saveRevision(ctx, tx, user, "冻结更正上场", j.Detail, before, j)
	}
	if _, err = tx.Exec(ctx, `INSERT INTO manager_revision_receipts(job,market,serial,nonce,response) VALUES($1::text::bigint,$2,$3,$4::text::uuid,$5)`, j.ID, j.Market, res.Applied, j.Nonce, res); err != nil {
		return err
	}
	// Insert all new versions in one transaction, and verify that every prior
	// version is still current. No history is rewritten, even on first publish.
	if err = appendRevisions(ctx, tx, p, j); err != nil {
		return err
	}
	if j.Prepared {
		tip, err := lockedRun(ctx, tx, strconv.FormatInt(p.Runs[len(p.Runs)-1], 10))
		if err != nil {
			return err
		}
		if tip.Steps["publish"] != "waiting" || tip.Steps["settle"] != "done" || tip.Generation != res.Generation {
			return dailyError("待上场结算发生变化")
		}
		tip.Steps["publish"] = "done"
		tip.Actors["publish"] = j.Operator
		tip.At["publish"] = res.At
		tip.Detail = "已按更正申请 " + j.ID + " 上场，原结算单仅供查阅"
		observeReceipt(&tip, res)
		if err = tip.save(ctx, tx); err != nil {
			return err
		}
	}
	j.State, j.Detail, j.Confirmed = "applied", "", res.At.UTC().Format(time.RFC3339Nano)
	j.ActiveDay, j.Fills, j.Available = res.ActiveDay, res.Fills, minorDisplay(res.Available, q.Current.Digits)
	j.Revision = strconv.FormatInt(res.Applied, 10)
	return saveRevision(ctx, tx, user, "更正上场确认", "交易端已确认更正版本", before, j)
}

func appendRevisions(ctx context.Context, tx pgx.Tx, p revisionPlan, j revisionJob) error {
	batch := new(pgx.Batch)
	for i, row := range p.Rows {
		var card *dailyCard
		if i == 0 {
			card = &p.First
		}
		batch.Queue(`INSERT INTO manager_revision_entries(job,run,version,card,statement,evidence)
   SELECT $1::text::bigint,d.run,d.version+1,coalesce($2::jsonb,d.card),$3,$4 FROM manager_effective_days d
   WHERE d.run=$5 AND d.version=$6::text::bigint AND d.market=$7 AND d.day=$8::date AND d.published=$9`,
			j.ID, card, row.After.Statement, p.Days[i].Bill.Evidence(), p.Runs[i], row.Before.Version, j.Market, row.Day, row.Before.Published)
	}
	result := tx.SendBatch(ctx, batch)
	defer result.Close()
	for range p.Rows {
		tag, err := result.Exec()
		if err != nil {
			return err
		}
		if tag.RowsAffected() != 1 {
			return dailyError("更正前有效版本已变化")
		}
	}
	return result.Close()
}

func tickRevision(ctx context.Context, db *pgxpool.Pool, id string) error {
	path := os.Getenv("MANAGER_MARKET_SOCKET")
	connected := marketwire.Connected(path)
	var q marketwire.Request
	err := pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
		var err error
		q, err = claimRevision(ctx, tx, id, connected)
		return err
	})
	if err != nil || q.Nonce == "" {
		return err
	}
	ctx, finish := registeredContext(ctx, q)
	defer finish()
	res, e := marketwire.Send(ctx, path, q)
	return pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error { return confirmRevision(ctx, tx, q, res, e != nil) })
}

func publishRevisions(ctx context.Context, db *pgxpool.Pool) error {
	rows, err := db.Query(ctx, `SELECT id::text FROM manager_revision_jobs WHERE
 (state='queued' AND (due IS NULL OR due<=clock_timestamp())) OR
 (state='running' AND changed_at<clock_timestamp()-interval '30 seconds') ORDER BY changed_at LIMIT 8`)
	if err != nil {
		return err
	}
	ids, err := pgx.CollectRows(rows, pgx.RowTo[string])
	if err != nil {
		return err
	}
	var wg sync.WaitGroup
	errs := make([]error, len(ids))
	for i, id := range ids {
		wg.Go(func() { errs[i] = tickRevision(ctx, db, id) })
	}
	wg.Wait()
	return errors.Join(errs...)
}

package main

import (
	"context"
	"errors"
	"net/http"
	"os"
	"strconv"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"gtrader/manager/internal/marketwire"
)

func (s scheduleService) revisions(c *gin.Context) {
	m := c.Query("market")
	before := c.DefaultQuery("before", "9223372036854775807")
	n, e := strconv.ParseInt(before, 10, 64)
	if e != nil || n <= 0 || !opsCode.MatchString(m) {
		fail(c, 400, "请核对市场及历史游标")
		return
	}
	ctx := c.Request.Context()
	var items []revisionJob
	var current []revisionCurrent
	var busy bool
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		rows, err := tx.Query(ctx, `SELECT data FROM manager_revision_jobs WHERE market=$1 AND id<$2 ORDER BY id DESC LIMIT 101`, m, n)
		if err != nil {
			return err
		}
		if items, err = pgx.CollectRows(rows, pgx.RowTo[revisionJob]); err != nil {
			return err
		}
		rows, err = tx.Query(ctx, currentSQL, m)
		if err != nil {
			return err
		}
		if current, err = pgx.CollectRows(rows, pgx.RowToStructByPos[revisionCurrent]); err != nil {
			return err
		}
		busy, err = revisionBusy(ctx, tx, m)
		return err
	})
	if err != nil {
		rollFail(c, err)
		return
	}
	c.JSON(200, gin.H{"market": m, "items": items[:min(len(items), 100)], "hasMore": len(items) > 100, "current": current, "busy": busy, "connected": marketwire.Connected(os.Getenv("MANAGER_MARKET_SOCKET"))})
}

func (s scheduleService) revision(c *gin.Context) {
	id, ok := idOf(c)
	if !ok {
		return
	}
	var j revisionJob
	ctx := c.Request.Context()
	var rows []revisionRow
	err := s.db.QueryRow(ctx, `SELECT j.data,coalesce(p.payload->'Rows','[]'::jsonb) FROM manager_revision_jobs j LEFT JOIN manager_revision_plans p ON p.job=j.id WHERE j.id=$1::text::bigint`, id).Scan(&j, &rows)
	if err != nil {
		rollFail(c, err)
		return
	}
	j.Rows = rows
	c.JSON(200, j)
}

func (s scheduleService) previewRevision(c *gin.Context) {
	var in revisionInput
	if !readBody(c, &in) {
		return
	}
	ctx := c.Request.Context()
	var id string
	err := pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		var err error
		id, err = requestRevision(ctx, tx, actor(c).Username, in)
		return err
	})
	if err != nil {
		rollFail(c, err)
		return
	}
	c.JSON(http.StatusOK, gin.H{"id": id})
}

func revisionAdjustment(text string) (int64, bool) {
	if text == "" {
		return 0, true
	}
	n, err := strconv.ParseInt(text, 10, 64)
	return n, err == nil && strconv.FormatInt(n, 10) == text && n >= -marketwire.MaxPosition && n <= marketwire.MaxPosition
}

func requestRevision(ctx context.Context, tx pgx.Tx, user string, in revisionInput) (string, error) {
	adjustment, ok := revisionAdjustment(in.Adjustment)
	if !ok {
		return "", rollIssue{400, "持仓调整手数须为 -1000000000 至 1000000000 的整数"}
	}
	in.Adjustment = strconv.FormatInt(adjustment, 10)
	if !opsCode.MatchString(in.Market) || !opsDate(in.Day) || !validText(in.Target, 80) || !validText(in.Reason, 200) ||
		in.Mark == "" && !in.Rates && adjustment == 0 || in.Mark != "" && (!opsDecimal.MatchString(in.Mark) || rateNumber(in.Mark).Sign() <= 0) {
		return "", rollIssue{400, "请核对范围、结算日期、更正价、费率、持仓及原因"}
	}
	j := revisionJob{revisionInput: in, State: "computing", Mode: "manual", Proposer: user, Created: time.Now().UTC().Format(time.RFC3339Nano)}
	if _, err := revisionScope(ctx, tx, in); err != nil {
		return "", err
	}
	if err := checkOperator(ctx, tx, user, "settlement.correct"); err != nil {
		return "", err
	}
	var exists bool
	if err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_effective_days WHERE market=$1 AND day=$2::date)`, j.Market, j.Day).Scan(&exists); err != nil {
		return "", err
	}
	if !exists {
		return "", dailyError("选择的交易日尚无可更正的结算单")
	}
	if err := tx.QueryRow(ctx, `INSERT INTO manager_revision_jobs(market,state,data,request_id) VALUES($1,'computing','{}',$2) RETURNING id::text`, j.Market, requestID(ctx)).Scan(&j.ID); err != nil {
		return "", err
	}
	return j.ID, saveRevision(ctx, tx, user, "请求结算更正试算", in.Reason, revisionJob{State: j.State}, j)
}

type revisionAction struct{ Action, Reason, Mode, Due string }

func (a revisionAction) grants() []string {
	switch a.Action {
	case "submit", "cancel":
		return []string{"settlement.correct"}
	case "approve", "reject":
		return []string{"review"}
	case "publish", "resolve":
		return []string{"settlement.republish", "platform.run"}
	}
	return nil
}

func lockedRevision(ctx context.Context, tx pgx.Tx, id string) (j revisionJob, err error) {
	var market string
	if err = tx.QueryRow(ctx, `SELECT market FROM manager_revision_jobs WHERE id=$1::text::bigint`, id).Scan(&market); err != nil {
		return
	}
	if err = scheduleLock(ctx, tx, market); err != nil {
		return
	}
	err = tx.QueryRow(ctx, `SELECT data FROM manager_revision_jobs WHERE id=$1::text::bigint FOR UPDATE`, id).Scan(&j)
	return
}

func revisionBusy(ctx context.Context, tx pgx.Tx, m string) (bool, error) {
	// Readers in repeatable-read transactions must see a fresh epoch.
	if _, err := tx.Exec(ctx, "SELECT epoch FROM manager_revision_epochs WHERE market=$1 FOR SHARE", m); err != nil {
		return false, err
	}
	var busy bool
	err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_revision_jobs WHERE market=$1 AND
 (state IN ('running','frozen') OR (state='queued' AND data->>'nonce'<>'') OR
 (state IN ('pending','approved','queued') AND data->>'prepared'='true')))`, m).Scan(&busy)
	return busy, err
}

// Lock the market only for state comparisons, never during historical replay.
// A prepared original may not be consumed once a correction is submitted.
func revisionBase(ctx context.Context, tx pgx.Tx, j revisionJob, p revisionPlan) error {
	// Bind the reviewed movement to the immutable plan. Old price-only
	// plans do not have an adjustment field and decode as zero.
	n, ok := revisionAdjustment(j.Adjustment)
	if !ok || n != p.Days[0].Delta || j.Day != p.Rows[0].Day || j.Through != p.Rows[len(p.Rows)-1].Day || j.Prepared == p.Rows[len(p.Rows)-1].Before.Published {
		return dailyError("持仓调整、结算区间或上场状态与试算不符")
	}
	// Pin group membership through the final dispatch registration. This
	// short control transaction does no calculation or socket I/O.
	if _, e := tx.Exec(ctx, "SELECT id FROM manager_accounts WHERE id=$1 FOR SHARE", p.First.Terms.Account); e != nil {
		return e
	}
	group, err := revisionScope(ctx, tx, j.revisionInput)
	if err != nil {
		return err
	}
	if p.Rows[0].Before.Group != group {
		return dailyError("账户分组已变化，请重新试算")
	}
	var serial int64
	var current bool
	err = tx.QueryRow(ctx, `SELECT coalesce((SELECT max(serial) FROM manager_revision_receipts WHERE market=$1),0),
 (SELECT run=$2 AND published=$3 FROM manager_effective_days WHERE market=$1 ORDER BY day DESC LIMIT 1)
 AND NOT EXISTS(SELECT FROM manager_market_runs WHERE market=$1 AND NOT superseded AND NOT closed
 AND (data#>>'{steps,settle}' IN ('running','frozen') OR (data#>>'{steps,settle}'='queued' AND data->'actors' ? 'resolve.settle') OR data#>>'{steps,publish}' IN ('running','frozen','queued')))`,
		j.Market, p.Runs[len(p.Runs)-1], !j.Prepared).Scan(&serial, &current)
	if err != nil {
		return err
	}
	if serial != p.Previous || !current {
		return dailyError("已有新结算、未决操作或有效版本已变化，须重新试算")
	}
	if j.Rates {
		original := p.First.Snapshot
		now, err := loadRateSnapshot(ctx, tx, original.Account, original.Contract, j.Day)
		if err != nil {
			return pricingError(err)
		}
		oldDigest, err := fundDigest(original)
		if err != nil {
			return err
		}
		newDigest, err := fundDigest(now)
		if err != nil {
			return err
		}
		if oldDigest != newDigest {
			return dailyError("试算后已批准费率发生变化，请重新试算")
		}
	}
	if j.Mark != "" {
		var invalid bool
		if err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_ops_rule WHERE contract=$1 AND day=$2::date AND $3::text::numeric NOT BETWEEN lowerlimit AND upperlimit)`, p.First.Terms.Contract, j.Day, j.Mark).Scan(&invalid); err != nil {
			return err
		}
		if invalid {
			return dailyError("更正价已超出允许范围，请重新试算")
		}
	}
	return nil
}

func (s scheduleService) revisionAction(c *gin.Context) {
	id, ok := idOf(c)
	if !ok {
		return
	}
	var a revisionAction
	if !readBody(c, &a) {
		return
	}
	for _, g := range a.grants() {
		if !actor(c).Can(g) {
			fail(c, 403, "没有更正操作权限")
			return
		}
	}
	user := actor(c).Username
	ctx := c.Request.Context()
	var stale string
	err := pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		var err error
		stale, err = actRevision(ctx, tx, user, id, a)
		return err
	})
	if err != nil {
		rollFail(c, err)
		return
	}
	if stale != "" {
		fail(c, 409, stale)
		return
	}
	c.JSON(200, gin.H{"ok": true})
}

// A stale decision is durable. Callers must commit it before reporting the
// conflict to the operator. No publication is issued from this transaction.
func actRevision(ctx context.Context, tx pgx.Tx, user, id string, a revisionAction) (string, error) {
	if len(a.grants()) == 0 || !validText(a.Reason, 200) || a.Action != "publish" && (a.Mode != "" || a.Due != "") {
		return "", rollIssue{400, "请检查操作、模式与原因"}
	}
	var stale string
	j, err := lockedRevision(ctx, tx, id)
	if err != nil {
		return "", err
	}
	if err = checkOperator(ctx, tx, user, a.grants()...); err != nil {
		return "", err
	}
	before := j
	bad := dailyError("请刷新并核对更正状态，禁止重复操作")
	if a.Action == "cancel" {
		if j.Proposer != user {
			return "", rollIssue{403, "仅发起人可以撤回"}
		}
		if j.Nonce != "" || j.State != "preview" && j.State != "pending" && j.State != "approved" && j.State != "queued" {
			return "", bad
		}
		j.State, j.Detail = "cancelled", a.Reason
	} else if a.Action == "resolve" {
		if j.State != "frozen" || j.Nonce == "" {
			return "", bad
		}
		j.State, j.Detail = "queued", "仅查原回执，禁止重复上场"
		j.LookupBy = user
	} else {
		p, e := readRevisionPlan(ctx, tx, id)
		if e != nil {
			return "", e
		}
		switch a.Action {
		case "submit":
			if j.State != "preview" {
				return "", bad
			}
			if user != j.Proposer {
				return "", rollIssue{403, "仅发起人可以提交试算"}
			}
			j.State = "pending"
		case "approve", "reject":
			if j.State != "pending" {
				return "", bad
			}
			if user == j.Proposer || j.Prepared && (user == p.Proposer || user == p.Settler) {
				return "", rollIssue{403, "请由独立复核人处理"}
			}
			j.Reviewer = user
			j.ReviewedAt = time.Now().UTC().Format(time.RFC3339Nano)
			if a.Action == "reject" {
				j.State, j.Detail = "rejected", a.Reason
			} else {
				j.State = "approved"
			}
		case "publish":
			if j.State != "approved" {
				return "", bad
			}
			if user == j.Proposer || user == j.Reviewer {
				return "", rollIssue{403, "请由独立的上场主管执行"}
			}
			if a.Mode == "" {
				a.Mode = "manual"
			}
			if a.Mode == "timed" {
				when, e := time.Parse(time.RFC3339, a.Due)
				if e != nil || !when.After(time.Now()) || when.Year() > 9999 {
					return "", rollIssue{400, "请指定带时区的未来上场时间"}
				}
				j.Due = when.UTC().Format(time.RFC3339Nano)
			} else if a.Mode != "manual" || a.Due != "" {
				return "", rollIssue{400, "仅支持人工或定时更正上场"}
			}
			j.Mode, j.Operator, j.State = a.Mode, user, "queued"
		}
		if j.State != "rejected" {
			if err = revisionBase(ctx, tx, j, p); err != nil {
				var issue rollIssue
				if !errors.As(err, &issue) {
					return "", err
				}
				j = before
				j.State, j.Detail, stale = "stale", issue.reason, issue.reason
			}
		}
	}
	return stale, saveRevision(ctx, tx, user, "结算更正 "+a.Action, a.Reason, before, j)
}

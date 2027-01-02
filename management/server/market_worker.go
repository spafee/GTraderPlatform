package main

import (
	"context"
	"encoding/json"
	"errors"
	"log"
	"net"
	"os"
	"sync"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
	"gtrader/manager/internal/marketwire"
)

// The owner has three pending-day slots and a separate live generation.
// Calculation and control are independently driven. The combined lane is
// used by deterministic step-by-step tests.
type marketLane uint8

const (
	combinedLane marketLane = iota
	controlLane
	settlementLane
)

func (lane marketLane) accepts(step string) bool {
	return lane == combinedLane || (step == "settle") == (lane == settlementLane)
}

const pendingMarketDays = 3

type marketCommand struct {
	id, user string
	request  marketwire.Request
}

func runMarketSchedules(ctx context.Context, db *pgxpool.Pool) error {
	return runMarketLane(ctx, db, time.Now(), controlLane)
}

func runMarketsAt(ctx context.Context, db *pgxpool.Pool, now time.Time) error {
	return runMarketLane(ctx, db, now, combinedLane)
}
func runSettlements(ctx context.Context, db *pgxpool.Pool) error {
	return runMarketLane(ctx, db, time.Now(), settlementLane)
}
func runMarketLane(ctx context.Context, db *pgxpool.Pool, now time.Time, lane marketLane) error {
	if os.Getenv("MANAGER_MARKET_SOCKET") == "" {
		return nil
	}
	selection, cancel := context.WithTimeout(ctx, 12*time.Second)
	defer cancel()
	rows, err := db.Query(selection, `SELECT market FROM manager_market_versions WHERE state='active' AND (enabled OR scope='daily')
 UNION SELECT market FROM manager_market_runs WHERE NOT superseded AND NOT closed`)
	if err != nil {
		return err
	}
	markets, err := pgx.CollectRows(rows, pgx.RowTo[string])
	if err != nil {
		return err
	}
	var wg sync.WaitGroup
	parallel := 8
	if lane == settlementLane {
		// Leave headroom for control traffic while archives are being read.
		parallel = 4
	}
	slots := make(chan struct{}, parallel)
	errs := make([]error, len(markets))
	for i, m := range markets {
		select {
		case slots <- struct{}{}:
		case <-ctx.Done():
			wg.Wait()
			return ctx.Err()
		}
		wg.Go(func() {
			defer func() { <-slots }()
			// The deadline starts on entry to this lane, not while the owner
			// is still waiting behind other accounts.
			owner, stop := context.WithTimeout(ctx, 12*time.Second)
			defer stop()
			errs[i] = tickLane(owner, db, m, now, lane)
		})
	}
	wg.Wait()
	return errors.Join(errs...)
}

func (r clockRun) eligible(step string, now time.Time) bool {
	if !r.ready(step) {
		return false
	}
	switch r.Steps[step] {
	case "queued":
		return true
	case "waiting":
		due, ok := r.Due[step]
		return r.mode(step) == "immediate" || r.mode(step) == "timed" && ok && !now.Before(due)
	}
	return false
}

func (r clockRun) awaitingPost() bool {
	return r.Steps["cutoff"] == "done" && r.Steps["publish"] != "done"
}
func pendingDays(runs []clockRun) int {
	n := 0
	for _, r := range runs {
		if r.awaitingPost() {
			n++
		}
	}
	return n
}

// Never stall today's switch waiting for a prior review. Settlement and
// publication must consume the oldest unposted prefix in order.
type marketCandidate struct {
	run  clockRun
	step string
}

func marketCandidates(runs []clockRun, now time.Time) []marketCandidate {
	var options []marketCandidate
	// Querying existing evidence never consumes another slot.
	for _, r := range runs {
		for _, step := range marketSteps {
			if r.Steps[step] == "queued" && r.Actors["resolve."+step] != "" {
				options = append(options, marketCandidate{r, step})
			}
		}
	}
	add := func(r clockRun, step string) {
		if r.Rates != nil && r.eligible(step, now) && r.Actors["resolve."+step] == "" {
			options = append(options, marketCandidate{r, step})
		}
	}
	for _, r := range runs {
		add(r, "roll")
		if pendingDays(runs) < pendingMarketDays {
			add(r, "cutoff")
		}
	}
	for _, r := range runs {
		if r.Steps["publish"] == "done" {
			continue
		}
		add(r, "settle")
		add(r, "publish")
		break
	}
	return options
}

func (r clockRun) validateDispatch(ctx context.Context, tx pgx.Tx, step, user string) error {
	if err := checkOperator(ctx, tx, r.Proposer, "settlement.write", "platform.run"); err != nil {
		return err
	}
	if err := checkOperator(ctx, tx, r.PlanReviewer, "review"); err != nil {
		return err
	}
	if user != r.Proposer {
		if err := checkOperator(ctx, tx, user, "settlement.write", "platform.run"); err != nil {
			return err
		}
	}
	if step == "publish" {
		if r.Reviewer == r.Settler || r.Reviewer == r.Proposer || r.Reviewer == user {
			return rollIssue{403, "需要独立复核"}
		}
		if err := checkOperator(ctx, tx, r.Reviewer, "review"); err != nil {
			return err
		}
	}
	d, err := scheduleDates(ctx, tx, r.Market, r.Day)
	if err != nil {
		return err
	}
	if r.marketDates != d {
		return rollIssue{409, "日历或市场时区已变化"}
	}
	due, err := scheduleInstants(d, r.Plan)
	if err != nil {
		return err
	}
	for k, when := range due {
		if !when.Equal(r.Due[k]) {
			return rollIssue{409, "计划时间已变化"}
		}
	}
	return nil
}
func (r clockRun) update(ctx context.Context, tx pgx.Tx, user, action, reason string, before json.RawMessage) error {
	if err := r.save(ctx, tx); err != nil {
		return err
	}
	return audit(ctx, tx, user, action, r.target(), reason, before, r)
}

// The lock protects selection and intent insertion only. No database
// connection is held while waiting on the external simulator.
func claimMarket(ctx context.Context, tx pgx.Tx, m string, now time.Time, connected bool) (cmd marketCommand, err error) {
	return claimLane(ctx, tx, m, now, connected, combinedLane)
}
func claimLane(ctx context.Context, tx pgx.Tx, m string, now time.Time, connected bool, lane marketLane) (cmd marketCommand, err error) {
	if err = scheduleLock(ctx, tx, m); err != nil {
		return
	}
	var issue rollIssue
	// A gap in tomorrow's calendar must not disable earlier publication.
	if lane != settlementLane {
		if err = planNextRun(ctx, tx, m); err != nil && !errors.As(err, &issue) {
			return
		}
	}
	rows, e := tx.Query(ctx, `SELECT data FROM manager_market_runs WHERE market=$1 AND NOT superseded AND NOT closed ORDER BY day FOR UPDATE`, m)
	if e != nil {
		return cmd, e
	}
	runs, e := pgx.CollectRows(rows, pgx.RowTo[clockRun])
	if e != nil {
		return cmd, e
	}
	for _, r := range runs {
		for _, step := range marketSteps {
			if r.Steps[step] != "running" || !lane.accepts(step) {
				continue
			}
			var stale bool
			if e = tx.QueryRow(ctx, `SELECT started_at<clock_timestamp()-interval '30 seconds' FROM manager_market_intents WHERE run=$1::text::bigint AND step=$2`, r.ID, step).Scan(&stale); e != nil || !stale {
				return cmd, e
			}
			before, _ := json.Marshal(r)
			r.Steps[step] = "frozen"
			r.Detail = "执行结果未知，仅可查证原回执"
			return cmd, r.update(ctx, tx, r.Actors[step], "时点执行超时 "+step, r.Detail, before)
		}
	}
	if !connected {
		return cmd, nil
	}
	for _, option := range marketCandidates(runs, now) {
		if !lane.accepts(option.step) {
			continue
		}
		if option.step == "settle" || option.step == "publish" {
			busy, e := revisionBusy(ctx, tx, m)
			if e != nil {
				return cmd, e
			}
			if busy {
				continue
			}
		}
		chosen, e := claimStep(ctx, tx, option.run, option.step)
		if e != nil || chosen.id != "" {
			return chosen, e
		}
	}
	return cmd, nil
}
func claimStep(ctx context.Context, tx pgx.Tx, r clockRun, step string) (cmd marketCommand, err error) {
	var issue rollIssue
	user := r.Actors[step]
	if user == "" {
		user = r.Proposer
	}
	before, _ := json.Marshal(r)
	q := marketwire.Request{Key: marketwire.Key{Market: r.Market, Day: r.Day, Next: r.Next, Version: r.Version, Action: step}}
	// A previous intent is authoritative even if the original worker died.
	e := tx.QueryRow(ctx, "SELECT nonce::text FROM manager_market_intents WHERE run=$1::text::bigint AND step=$2", r.ID, step).Scan(&q.Nonce)
	switch {
	case e == nil:
		user = r.Actors["resolve."+step]
		if user == "" {
			return cmd, errors.New("intent already claimed")
		}
		if e = checkOperator(ctx, tx, user, "settlement.write", "platform.run"); e != nil {
			if !errors.As(e, &issue) {
				return cmd, e
			}
			r.Steps[step] = "frozen"
			r.Detail = issue.reason
			return cmd, r.update(ctx, tx, user, "暂缓查证 "+step, r.Detail, before)
		}
		q.Lookup = true
		_, e = tx.Exec(ctx, "UPDATE manager_market_intents SET started_at=clock_timestamp() WHERE nonce=$1::text::uuid", q.Nonce)
	case errors.Is(e, pgx.ErrNoRows):
		if r.Actors["resolve."+step] != "" {
			r.Steps[step] = "frozen"
			r.Detail = "原执行登记缺失，禁止重发"
			return cmd, r.update(ctx, tx, user, "查证异常 "+step, r.Detail, before)
		}
		deferStep := func(e error, reason string) (marketCommand, error) {
			if !errors.As(e, &issue) {
				return cmd, e
			}
			// Repeated preflight failures use a separate slot when the
			// other lane has an unresolved receipt, even for the same reason.
			detail := &r.Detail
			if r.stepIn("frozen") != "" {
				detail = &r.Deferred
			}
			if r.Steps[step] == "queued" {
				r.Steps[step] = "waiting"
				delete(r.Actors, step)
			} else if *detail == issue.reason {
				return cmd, nil
			}
			*detail = issue.reason
			return cmd, r.update(ctx, tx, user, reason, issue.reason, before)
		}
		if e = r.validateDispatch(ctx, tx, step, user); e != nil {
			return deferStep(e, "暂缓分市场调度 "+step)
		}
		if step == "cutoff" {
			if e = pinDaily(ctx, tx, r); e != nil {
				return deferStep(e, "暂缓登记费率")
			}
		}
		e = tx.QueryRow(ctx, "INSERT INTO manager_market_intents(run,step) VALUES($1::text::bigint,$2) RETURNING nonce::text", r.ID, step).Scan(&q.Nonce)
		r.Actors[step] = user
		if step == "settle" {
			r.Settler = user
		}
	}
	if e != nil {
		return cmd, e
	}
	pair, e := readDaily(ctx, tx, r)
	if e != nil {
		return cmd, e
	}
	q.Current, q.Following = pair.Current.Terms, pair.Next.Terms
	if step == "publish" {
		q.Expected, q.RequireCarry = r.Evidence, true
	}
	if !q.Valid() {
		return cmd, dailyError("执行登记与费率快照不匹配")
	}
	r.progress(step, "running")
	action := "分市场调度 "
	if q.Lookup {
		action = "查证原回执 "
	}
	cmd = marketCommand{r.ID, user, q}
	return cmd, r.update(ctx, tx, user, action+step, "已登记", before)
}
func confirmMarket(ctx context.Context, tx pgx.Tx, cmd marketCommand, res marketwire.Receipt, unknown bool) error {
	r, err := lockedRun(ctx, tx, cmd.id)
	if err != nil {
		return err
	}
	q := cmd.request
	step := q.Action
	if r.Steps[step] != "running" {
		return rollIssue{409, "批次状态已变化"}
	}
	before, _ := json.Marshal(r)
	mismatch := unknown || !res.Confirms(q.Key) || (step != "cutoff" && res.Generation != r.Generation) || (step == "publish" && res.Evidence != r.Evidence)
	var bill dailyStatement
	if !mismatch {
		var issue rollIssue
		bill, err = verifyOwner(ctx, tx, r, res)
		if err != nil && !errors.As(err, &issue) {
			return err
		}
		mismatch = err != nil
	}
	if mismatch {
		r.Steps[step] = "frozen"
		r.Detail = "原回执未确认或与本批次不一致，禁止重复执行"
		if err != nil {
			r.Detail = err.Error() + "，已冻结"
		}
		if !unknown && res.Key == q.Key && res.Code != "" && res.Code != "applied" {
			r.Detail = "模拟端未确认，已冻结 · " + res.Code
		}
		return r.update(ctx, tx, cmd.user, "冻结分市场步骤 "+step, r.Detail, before)
	}
	tag, err := tx.Exec(ctx, `UPDATE manager_market_intents SET response=$4 WHERE run=$1::text::bigint AND step=$2 AND nonce=$3::text::uuid AND response IS NULL`, cmd.id, step, q.Nonce, res)
	if err != nil {
		return err
	}
	if tag.RowsAffected() != 1 {
		return rollIssue{409, "回执不匹配"}
	}
	r.progress(step, "done")
	r.At[step] = res.At
	r.Generation = res.Generation
	observeReceipt(&r, res)
	if step == "publish" {
		if err = postDaily(ctx, tx, r, res, bill); err != nil {
			return err
		}
	}
	if step == "settle" {
		// Historical approvals never stall a future ordinary close. A new
		// tip invalidates an old estimate before it can be sent.
		var old revisionJob
		e := tx.QueryRow(ctx, `SELECT data FROM manager_revision_jobs WHERE market=$1 AND state IN ('pending','approved','queued')
 AND data->>'prepared'='false' AND data->>'nonce'='' FOR UPDATE`, r.Market).Scan(&old)
		if e == nil {
			next := old
			next.State, next.Detail = "stale", "已产生新结算日，请重新追溯试算"
			if e = saveRevision(ctx, tx, cmd.user, "更正预览过期", next.Detail, old, next); e != nil {
				return e
			}
		} else if !errors.Is(e, pgx.ErrNoRows) {
			return e
		}
		r.Statement = &bill
		r.Evidence = res.Evidence
	}
	return r.update(ctx, tx, cmd.user, "确认分市场步骤 "+step, "模拟交易端已确认", before)
}
func observeReceipt(r *clockRun, res marketwire.Receipt) {
	if res.ActiveDay >= r.ActiveDay {
		r.ActiveDay = res.ActiveDay
	}
	if len(res.Fills) > len(r.Fills) || len(res.Fills) == len(r.Fills) && res.Fills > r.Fills {
		r.Fills = res.Fills
	}
	if !res.At.Before(r.OwnerAt) {
		r.OwnerAt = res.At
		r.ActiveVersion = res.ActiveVersion
		r.Available = minorDisplay(res.Available, res.Current.Digits)
	}

}
func tickMarket(ctx context.Context, db *pgxpool.Pool, m string, now time.Time) error {
	return tickLane(ctx, db, m, now, combinedLane)
}
func tickLane(ctx context.Context, db *pgxpool.Pool, m string, now time.Time, lane marketLane) error {
	path := os.Getenv("MANAGER_MARKET_SOCKET")
	connected := marketwire.Connected(path)
	var cmd marketCommand
	// A single approval snapshot covers both days, account funds and all
	// reference data. The database transaction ends before the owner is called.
	err := pgx.BeginTxFunc(ctx, db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		var e error
		cmd, e = claimLane(ctx, tx, m, now, connected, lane)
		return e
	})
	// Concurrent workers can lose selection with a serialization failure.
	// This transaction was aborted. Leave selection to the next scheduler tick.
	var conflict *pgconn.PgError
	if errors.As(err, &conflict) && conflict.Code == "40001" {
		return nil
	}
	if err != nil || cmd.id == "" {
		return err
	}
	ctx, finish := registeredContext(ctx, cmd.request)
	defer finish()
	started := time.Now()
	receipt, e := marketwire.Send(ctx, path, cmd.request)
	if elapsed := time.Since(started); e != nil || !receipt.Confirms(cmd.request.Key) || elapsed >= 4*time.Second {
		op := ""
		var socket *net.OpError
		if errors.As(e, &socket) {
			op = socket.Op
		}
		log.Printf("market receipt stream=%s step=%s lookup=%t waited_ms=%d transport=%T timeout=%t code=%q confirmed=%t op=%q", m, cmd.request.Action, cmd.request.Lookup, elapsed.Milliseconds(), e, os.IsTimeout(e), receipt.Code, receipt.Confirms(cmd.request.Key), op)
	}
	return pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error { return confirmMarket(ctx, tx, cmd, receipt, e != nil) })
}

// Once a unique intent has committed, finishing this one exchange and
// persisting its outcome must not inherit an almost expired sweep deadline.
// Reserve time for recording the result within the 30 s recovery window.
// A missing answer remains frozen.
func registeredContext(parent context.Context, q marketwire.Request) (context.Context, context.CancelFunc) {
	return context.WithTimeout(context.WithoutCancel(parent), q.ResponseWindow()+4*time.Second)
}

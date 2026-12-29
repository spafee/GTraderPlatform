package main

import (
	"bufio"
	"bytes"
	"context"
	_ "embed"
	"encoding/json"
	"errors"
	"io"
	"os"
	"slices"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
	schema "github.com/santhosh-tekuri/jsonschema/v6"
)

//go:embed v2.schema.json
var v2Schema []byte

//go:embed v2.sql
var v2SQL string

var v2Validator = sync.OnceValues(func() (*schema.Schema, error) {
	doc, err := schema.UnmarshalJSON(bytes.NewReader(v2Schema))
	if err != nil {
		return nil, err
	}
	c := schema.NewCompiler()
	if err = c.AddResource("https://offline.invalid/v2.json", doc); err != nil {
		return nil, err
	}
	return c.Compile("https://offline.invalid/v2.json")
})

type observation map[string]any

func (r observation) text(key string) string { v, _ := r[key].(string); return v }
func (r observation) seq() uint64            { n, _ := strconv.ParseUint(r.text("sequence"), 10, 64); return n }
func (r observation) key(fields ...string) string {
	var b strings.Builder
	for _, f := range fields {
		b.WriteString(r.text(f))
		b.WriteByte('/')
	}
	return b.String()
}

type eventWindow struct {
	Rows        []observation
	Issues      map[string]int
	Cut         uint64
	Part, State string
	At          time.Time
}

func readPage(ctx context.Context, root *os.Root, name string, window *eventWindow) error {
	info, err := root.Lstat(name)
	if errors.Is(err, os.ErrNotExist) {
		if name != "events-1.jsonl" {
			window.Issues["缺少文件 "+name]++
		}
		return nil
	}
	if err != nil || !info.Mode().IsRegular() || info.Size() > 8<<20 {
		return errObservation
	}
	f, err := root.Open(name)
	if err != nil {
		return errObservation
	}
	defer f.Close()
	actual, err := f.Stat()
	if err != nil || !os.SameFile(info, actual) {
		return errObservation
	}
	reader := bufio.NewReaderSize(io.LimitReader(f, info.Size()), 16<<10)
	validator, err := v2Validator()
	if err != nil {
		return err
	}
	var last uint64
	for {
		if err := ctx.Err(); err != nil {
			return err
		}
		line, err := reader.ReadSlice('\n')
		if err == io.EOF {
			if len(line) > 0 {
				window.Issues["末行未完成"]++
			}
			break
		}
		if err != nil || len(window.Rows) >= 75000 {
			return errObservation
		}
		var row observation
		d := json.NewDecoder(bytes.NewReader(line))
		d.UseNumber()
		if !uniqueRuntimeFields(json.NewDecoder(bytes.NewReader(line)), 0) || d.Decode(&row) != nil || d.Decode(new(any)) != io.EOF || row.text("partition") != window.Part || row.text("kind") == "runtime" || (row.text("kind") == "binding") != (name == "bindings.jsonl") {
			return errObservation
		}
		if _, forged := row["resolved_account"]; forged {
			return errObservation
		}
		if validator.Validate(map[string]any(row)) != nil {
			return errObservation
		}
		if _, err := time.Parse("20060102", row.text("day")); err != nil {
			return errObservation
		}
		for k, v := range row {
			s, ok := v.(string)
			if k == "net_lots" && ok {
				if _, err := strconv.ParseInt(s, 10, 64); err != nil {
					return errObservation
				}
				continue
			}
			if !ok || s == "" || s[0] < '0' || s[0] > '9' {
				continue
			}
			if _, err := strconv.ParseUint(s, 10, 64); err != nil {
				return errObservation
			}
		}
		if row.seq() <= last {
			window.Issues["页内顺序异常"]++
		}
		last = row.seq()
		if last > window.Cut {
			window.Issues["晚于采样截止"]++
			continue
		}
		window.Rows = append(window.Rows, row)
	}
	return nil
}
func (w *eventWindow) check() error {
	slices.SortFunc(w.Rows, func(a, b observation) int {
		if a.seq() < b.seq() {
			return -1
		}
		if a.seq() > b.seq() {
			return 1
		}
		return 0
	})
	seen := map[string]observation{}
	fills := map[string]observation{}
	var corrections []observation
	revisions := map[string]string{}
	orders := map[string]bool{}
	bound := map[string]bool{}
	keep := w.Rows[:0]
	var last uint64
	for _, r := range w.Rows {
		if r.seq() == last {
			a, _ := json.Marshal(r)
			b, _ := json.Marshal(keep[len(keep)-1])
			if !bytes.Equal(a, b) {
				return errors.New("同序异内容，隔离本次观测")
			}
			w.Issues["重复序号"]++
			continue
		}
		if r.seq() != last+1 {
			w.Issues["观测序号缺口（含被覆盖的状态采样）"]++
		}
		last = r.seq()
		order := r.key("generation", "account", "book", "venue", "instrument", "order", "revision")
		exec := r.key("venue", "venue_session", "execution")
		binding := r.key("account", "book", "venue", "instrument")
		var identity string
		switch r.text("kind") {
		case "binding":
			bound[binding] = true
		case "submit":
			orders[order] = true
			identity = "order/" + order
		case "accepted", "fill", "rejected", "cancel_request", "cancelled":
			if !orders[order] {
				w.Issues["未找到原委托"]++
			}
			if r.text("kind") == "fill" {
				identity = "fill/" + exec
				if _, exists := fills[exec]; exists {
					fills[exec] = nil // Ambiguous even if both reports name the same account.
				} else {
					fills[exec] = r
					revisions[exec] = "0"
				}
			} else {
				identity = r.text("kind") + "/" + order + r.key("event", "cancel_request")
			}
		case "correction":
			identity = "correction/" + r.key("producer", "epoch", "source_sequence")
			f := fills[exec]
			prior, priorErr := strconv.ParseUint(r.text("prior"), 10, 64)
			revision, revisionErr := strconv.ParseUint(r.text("revision"), 10, 64)
			// Late reports retain the execution's scope even after rollover.
			if f == nil || f.key("day", "generation", "book") != r.key("day", "generation", "book") ||
				priorErr != nil || revisionErr != nil || revision == 0 || revision-1 != prior || r.text("prior") != revisions[exec] ||
				r.text("change") == "replace" && f.key("account", "instrument", "order") != r.key("account", "instrument", "order") {
				w.Issues["更正目标或前序不符"]++
			} else {
				revisions[exec] = r.text("revision")
				corrections = append(corrections, r)
			}
		case "position":
			if r["net_lots"] == nil {
				w.Issues["持仓不可用"]++
			}
		case "funds":
			if r["exposure"] == nil {
				w.Issues["资金不可用"]++
			}
		}
		if r.text("order") != "" && r.text("kind") != "correction" && !bound[binding] {
			w.Issues["缺少合约绑定"]++
		}
		if identity != "" {
			if old := seen[identity]; old != nil {
				w.Issues["重复业务标识或内容冲突"]++
			} else {
				seen[identity] = r
			}
		}
		keep = append(keep, r)
	}
	w.Rows = keep
	// A second fill may follow the correction in this same window.
	for _, r := range corrections {
		if f := fills[r.key("venue", "venue_session", "execution")]; f != nil {
			r["resolved_account"] = f.text("account")
		}
	}
	if last+1 < w.Cut {
		w.Issues["尾部观测缺口"]++
	}
	if len(keep) == 0 {
		w.Issues["无可用明细"]++
	}
	return nil
}

func collectWindow(ctx context.Context, dir string) (w eventWindow, err error) {
	s, at, err := readRuntimeFile(dir)
	if err != nil {
		return w, err
	}
	w = eventWindow{Part: s["partition"].(string), State: s["state"].(string), At: at, Issues: map[string]int{}}
	w.Cut, _ = strconv.ParseUint(s["sequence"].(string), 10, 64)
	if s["dropped"] != "0" {
		w.Issues["观测队列丢失"]++
	}
	if w.State == "aborted" {
		w.Issues["观测进程异常停止"]++
	}
	root, err := os.OpenRoot(dir)
	if err != nil {
		return w, errObservation
	}
	defer root.Close()
	for _, name := range []string{"bindings.jsonl", "events-0.jsonl", "events-1.jsonl"} {
		if err = readPage(ctx, root, name, &w); err != nil {
			return w, err
		}
	}
	return w, w.check()
}

func projectEvents(ctx context.Context, db *pgxpool.Pool) error { return projectWindow(ctx, db, false) }
func projectWindow(ctx context.Context, db *pgxpool.Pool, force bool) error {
	id, dir, ok := runtimeSource()
	if !ok {
		return nil
	}
	s, _, err := readRuntimeFile(dir)
	if err != nil {
		return err
	}
	var known string
	err = db.QueryRow(ctx, "SELECT seq::text FROM manager_v2_windows WHERE run=$1", id).Scan(&known)
	if err == nil && known == s["sequence"] && !force {
		return nil
	}
	if err != nil && !errors.Is(err, pgx.ErrNoRows) {
		return err
	}
	w, err := collectWindow(ctx, dir)
	if err != nil {
		return err
	}
	return pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
		tag, err := tx.Exec(ctx, `INSERT INTO manager_v2_windows VALUES($1,$2,$3::text::numeric,$4,$5,$6)
  ON CONFLICT(run) DO UPDATE SET seq=excluded.seq,seen_at=excluded.seen_at,diagnostics=excluded.diagnostics,state=excluded.state
  WHERE manager_v2_windows.part=excluded.part AND manager_v2_windows.seq<=excluded.seq AND (manager_v2_windows.seq<excluded.seq OR manager_v2_windows.seen_at=excluded.seen_at AND manager_v2_windows.state=excluded.state)`, id, w.Part, strconv.FormatUint(w.Cut, 10), w.At, w.Issues, w.State)
		if err != nil {
			return err
		}
		if tag.RowsAffected() != 1 {
			return errObservation
		}
		if _, err = tx.Exec(ctx, "CREATE TEMP TABLE incoming(seq text,day text,account text,kind text,body jsonb) ON COMMIT DROP"); err != nil {
			return err
		}
		_, err = tx.CopyFrom(ctx, pgx.Identifier{"incoming"}, []string{"seq", "day", "account", "kind", "body"}, pgx.CopyFromSlice(len(w.Rows), func(i int) ([]any, error) {
			r := w.Rows[i]
			account := r.text("account")
			if r.text("kind") == "correction" {
				account = r.text("resolved_account")
			}
			return []any{r.text("sequence"), r.text("day"), account, r.text("kind"), r}, nil
		}))
		if err != nil {
			return err
		}
		var conflict bool
		if err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM incoming i JOIN manager_v2_events e ON e.run=$1 AND e.seq=i.seq::numeric WHERE (e.body-'resolved_account')<>(i.body-'resolved_account'))`, id).Scan(&conflict); err != nil {
			return err
		}
		if conflict {
			return errObservation
		}
		_, err = tx.Exec(ctx, `INSERT INTO manager_v2_events SELECT $1,seq::numeric,day::date,account,kind,body FROM incoming ON CONFLICT DO NOTHING`, id)
		return err
	})
}

func (a accounts) events(c *gin.Context) {
	run, dir, ok := runtimeSource()
	if !ok {
		if dir != "" || run != "" {
			fail(c, 503, "观测配置无效")
			return
		}
		c.JSON(200, gin.H{"configured": false})
		return
	}
	day, account, kind := c.Query("day"), c.Query("account"), c.Query("kind")
	before := c.DefaultQuery("before", "18446744073709551615")
	if day != "" && !opsDate(day) || len(account) > 20 || len(kind) > 32 {
		fail(c, 400, "筛选无效")
		return
	}
	for _, v := range []string{before, account} {
		if v != "" {
			n, e := strconv.ParseUint(v, 10, 64)
			if e != nil || n == 0 || strconv.FormatUint(n, 10) != v {
				fail(c, 400, "编号无效")
				return
			}
		}
	}
	if before == "" {
		fail(c, 400, "游标无效")
		return
	}
	ctx := c.Request.Context()
	var part, cut, state string
	var at time.Time
	var issues map[string]int
	tx, err := a.db.BeginTx(ctx, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly})
	if err != nil {
		internal(c, err)
		return
	}
	defer tx.Rollback(ctx)
	err = tx.QueryRow(ctx, "SELECT part,seq::text,seen_at,diagnostics,state FROM manager_v2_windows WHERE run=$1", run).Scan(&part, &cut, &at, &issues, &state)
	if errors.Is(err, pgx.ErrNoRows) {
		fail(c, 503, "观测明细尚未就绪")
		return
	}
	if err != nil {
		internal(c, err)
		return
	}
	if pin := c.Query("cut"); pin != "" && pin != cut {
		fail(c, 409, "观测截止已变化，请刷新首页")
		return
	}
	current, _, err := readRuntimeFile(dir)
	stale := err != nil || current["partition"] != part || current["sequence"] != cut || time.Since(at) > 30*time.Second || at.After(time.Now().Add(2*time.Second)) || state != "running"
	// A later window can disprove an earlier resolution. Check the whole run
	// before filtering or paging, without changing the originally reported body.
	rows, err := tx.Query(ctx, `
 SELECT CASE WHEN e.kind='correction' AND target.account IS NULL
             THEN e.body-'resolved_account' ELSE e.body END
 FROM manager_v2_events e
 LEFT JOIN LATERAL (
   SELECT min(account) account FROM (
     SELECT f.account FROM manager_v2_events f
     WHERE e.kind='correction' AND e.account<>'' AND f.run=e.run AND f.kind='fill'
       AND (f.body->>'venue',f.body->>'venue_session',f.body->>'execution')
         = (e.body->>'venue',e.body->>'venue_session',e.body->>'execution')
     LIMIT 2
   ) fills HAVING count(*)=1
 ) target ON target.account=e.account
 WHERE e.run=$1 AND e.seq<$2::text::numeric AND ($3='' OR e.day=NULLIF($3,'')::date)
   AND ($4='' OR (e.account=$4 AND (e.kind<>'correction' OR target.account IS NOT NULL)))
   AND ($5='' OR e.kind=$5) ORDER BY e.seq DESC LIMIT 51`, run, before, day, account, kind)
	if err != nil {
		internal(c, err)
		return
	}
	items, err := pgx.CollectRows(rows, pgx.RowTo[observation])
	if err != nil {
		internal(c, err)
		return
	}
	for _, r := range items {
		for k := range r {
			if !slices.Contains(eventFields, k) {
				delete(r, k)
			}
		}
		if e, ok := r["exposure"].(map[string]any); ok {
			for k := range e {
				if !slices.Contains(balanceFields, k) {
					delete(e, k)
				}
			}
		}
	}
	c.JSON(200, gin.H{"configured": true, "run": run, "partition": part, "cut": cut, "at": at, "stale": stale, "state": state, "issues": issues, "items": items[:min(len(items), 50)], "more": len(items) > 50})
}

var balanceFields = strings.Fields("held_lots filled_lots commission used_margin frozen_margin frozen_fees available")
var eventFields = strings.Fields("day sequence generation account resolved_account book venue instrument venue_session execution order revision prior correction change event intent reservation cancel_request producer epoch source_sequence lots order_lots side net_lots price_ticks limit_ticks currency exposure kind reason")

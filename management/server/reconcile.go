package main

import (
	"context"
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	_ "embed"
	"encoding/hex"
	"encoding/json"
	"errors"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
)

//go:embed reconcile.sql
var reconcileSchema string

type reconciliation struct {
	db  *pgxpool.Pool
	key []byte
}

func registerReconcile(r *gin.RouterGroup, db *pgxpool.Pool) {
	api := r.Group("/reconcile", require("accounts.read"), require("funds.read"))
	svc := &reconciliation{db, []byte(rand.Text())}
	api.GET("", svc.history)
	api.GET("/context", svc.book)
	api.GET("/:id", svc.details)
	api.POST("/preview", require("funds.write"), svc.capture)
	api.POST("", require("funds.write"), svc.capture)
	api.POST("/:id/handle", require("funds.write"), svc.advance)
	api.POST("/:id/review", require("review"), svc.advance)
}

func reconcileFail(c *gin.Context, err error) {
	var issue reconcileIssue
	var pg *pgconn.PgError
	switch {
	case errors.As(err, &issue):
		fail(c, issue.status, issue.message)
	case errors.As(err, &pg) && (pg.Code == "23505" || pg.Code == "40001" || pg.Code == "40P01"):
		fail(c, 409, "对账记录已存在或账面发生变化，请刷新核对")
	default:
		internal(c, err)
	}
}

type reconcileInput struct {
	Account string `json:"account"`
	Source  string `json:"source"`
	CSV     string `json:"csv"`
	Reason  string `json:"reason"`
	Token   string `json:"token"`
}

// Approval acts on a persisted point-in-time observation. Rebuild the entire
// preview in a consistent snapshot, including account version and both quotes.
func (s *reconciliation) capture(c *gin.Context) {
	var input reconcileInput
	if !readBody(c, &input) {
		return
	}
	input.Reason = strings.TrimSpace(input.Reason)
	if !validText(input.Reason, 200) {
		fail(c, 400, "请填写 1 至 200 字的对账说明")
		return
	}
	preview := strings.HasSuffix(c.FullPath(), "/preview")
	p, ctx := actor(c), c.Request.Context()
	var snapshot reconcileSnapshot
	var id, token string
	opts := pgx.TxOptions{IsoLevel: pgx.RepeatableRead}
	if preview {
		opts.AccessMode = pgx.ReadOnly
	}
	err := pgx.BeginTxFunc(ctx, s.db, opts, func(tx pgx.Tx) error {
		view, err := reconcileBook(ctx, tx, p, input.Account, !preview)
		if err != nil {
			return err
		}
		snapshot, err = compareStatement(ctx, tx, view, input.Source, input.CSV)
		if err != nil {
			return err
		}
		raw, err := json.Marshal(snapshot)
		if err != nil {
			return err
		}
		mac := hmac.New(sha256.New, s.key)
		mac.Write([]byte(p.Username + "\x00" + input.Reason + "\x00"))
		mac.Write(raw)
		token = hex.EncodeToString(mac.Sum(nil))
		if preview {
			return nil
		}
		if !hmac.Equal([]byte(token), []byte(input.Token)) {
			return reconcileIssue{409, "对账条件已变化，请重新预览"}
		}
		digest := sha256.Sum256(raw)
		err = tx.QueryRow(ctx, `INSERT INTO manager_reconcile
   (account_id,day,cutoff,counter,external,digest,snapshot,issues,creator,reason)
   VALUES ($1,$2::text::date,$3::text::timestamptz,$4,$5,$6,$7,$8,$9,$10) RETURNING id::text`,
			input.Account, view.Day, view.Cutoff, view.Counter, view.External, hex.EncodeToString(digest[:]), raw, snapshot.Issues, p.Username, input.Reason).Scan(&id)
		if err != nil {
			return err
		}
		state := "pending"
		if snapshot.Issues > 0 {
			state = "open"
		}
		return reconcileEvent(ctx, tx, id, 1, state, p.Username, input.Reason, "录入资金对账", input.Account, "", snapshot.Issues)
	})
	if err != nil {
		reconcileFail(c, err)
		return
	}
	if preview {
		c.JSON(200, gin.H{"snapshot": snapshot, "token": token})
		return
	}
	c.JSON(200, gin.H{"id": id})
}

func reconcileEvent(ctx context.Context, tx pgx.Tx, id string, version int, state, username, reason, action, account, prior string, issues int) error {
	_, err := tx.Exec(ctx, `INSERT INTO manager_reconcile_events(reconcile_id,version,state,actor,reason) VALUES($1::text::bigint,$2,$3,$4,$5)`, id, version, state, username, reason)
	if err != nil {
		return err
	}
	var before any
	if prior != "" {
		before = gin.H{"state": prior, "version": version - 1}
	}
	return audit(ctx, tx, username, action, account, reason, before, gin.H{"reconciliation": id, "state": state, "version": version, "issues": issues})
}

type reconcileStatus struct {
	ID        string    `json:"id"`
	Account   string    `json:"account"`
	Day       string    `json:"day"`
	Cutoff    time.Time `json:"cutoff"`
	Counter   string    `json:"counter"`
	External  string    `json:"external"`
	Issues    int       `json:"issues"`
	Creator   string    `json:"creator"`
	CreatedAt time.Time `json:"createdAt"`
	State     string    `json:"state"`
	Version   int       `json:"version"`
	Actor     string    `json:"actor"`
}

const reconcileSelect = `SELECT r.id::text,r.account_id,to_char(r.day,'YYYY-MM-DD'),r.cutoff,r.counter,r.external,r.issues,r.creator,r.created_at,e.state,e.version,e.actor`
const reconcileFrom = ` FROM manager_reconcile r JOIN manager_accounts a ON a.id=r.account_id
 JOIN LATERAL (SELECT state,version,actor FROM manager_reconcile_events e WHERE e.reconcile_id=r.id ORDER BY version DESC LIMIT 1)e ON true
 WHERE ($1::boolean OR a.group_name=ANY($2::text[]) OR a.id=ANY($3::text[]))`

func (s *reconciliation) history(c *gin.Context) {
	focus, ok := approvalFocus(c)
	if !ok {
		return
	}
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	account, state, day := c.Query("account"), c.Query("state"), c.Query("day")
	if account != "" && !idPattern.MatchString(account) || day != "" && !opsDate(day) || state != "" && state != "open" && state != "pending" && state != "verified" && state != "tracked" {
		fail(c, 400, "请核对筛选条件")
		return
	}
	args := append(actor(c).scopeArgs(), account, state, day, focus)
	const from = reconcileFrom + ` AND ($4::text='' OR r.account_id=$4) AND ($5::text='' OR e.state=$5) AND ($6::text='' OR r.day=nullif($6,'')::date) AND ($7::bigint=0 OR r.id=$7)`
	ctx := c.Request.Context()
	var total int
	var items []reconcileStatus
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		if err := tx.QueryRow(ctx, "SELECT count(*)"+from, args...).Scan(&total); err != nil {
			return err
		}
		rows, err := tx.Query(ctx, reconcileSelect+from+" ORDER BY r.id DESC LIMIT $8 OFFSET $9", append(args, size, offset)...)
		if err != nil {
			return err
		}
		items, err = pgx.CollectRows(rows, pgx.RowToStructByPos[reconcileStatus])
		return err
	})
	if err != nil {
		reconcileFail(c, err)
		return
	}
	c.JSON(200, gin.H{"items": items, "total": total})
}

func readReconcile(c *gin.Context, tx pgx.Tx, lock bool) (reconcileStatus, error) {
	var out reconcileStatus
	id, err := strconv.ParseInt(c.Param("id"), 10, 64)
	if err != nil || id < 1 {
		return out, reconcileBad("对账编号无效")
	}
	sql := reconcileSelect + reconcileFrom + " AND r.id=$4"
	if lock {
		sql += " FOR UPDATE OF r FOR SHARE OF a"
	}
	rows, err := tx.Query(c.Request.Context(), sql, append(actor(c).scopeArgs(), id)...)
	if err != nil {
		return out, err
	}
	out, err = pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[reconcileStatus])
	if errors.Is(err, pgx.ErrNoRows) {
		return out, reconcileIssue{404, "对账记录不存在或超出范围"}
	}
	return out, err
}

func (s *reconciliation) details(c *gin.Context) {
	ctx := c.Request.Context()
	var status reconcileStatus
	var snapshot, events json.RawMessage
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		var err error
		status, err = readReconcile(c, tx, false)
		if err != nil {
			return err
		}
		return tx.QueryRow(ctx, `SELECT snapshot,(SELECT jsonb_agg(jsonb_build_object('actor',actor,'at',at,'state',state,'reason',reason,'version',version) ORDER BY version)
  FROM manager_reconcile_events WHERE reconcile_id=r.id) FROM manager_reconcile r WHERE id=$1::text::bigint`, status.ID).Scan(&snapshot, &events)
	})
	if err != nil {
		reconcileFail(c, err)
		return
	}
	c.JSON(200, gin.H{"status": status, "snapshot": snapshot, "events": events})
}

func (s *reconciliation) advance(c *gin.Context) {
	var in struct {
		Version  int    `json:"version"`
		Reason   string `json:"reason"`
		Decision string `json:"decision"`
	}
	if !readBody(c, &in) {
		return
	}
	review := strings.HasSuffix(c.FullPath(), "/review")
	in.Reason = strings.TrimSpace(in.Reason)
	if !validText(in.Reason, 200) || in.Version < 1 || review && in.Decision != "confirm" && in.Decision != "return" || !review && in.Decision != "" {
		fail(c, 400, "请核对版本、动作与处理说明")
		return
	}
	p, ctx := actor(c), c.Request.Context()
	var state string
	err := pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		row, err := readReconcile(c, tx, true)
		if err != nil {
			return err
		}
		if row.Version != in.Version {
			return reconcileIssue{409, "对账进度已更新，请刷新"}
		}
		action := "处理资金对账"
		if review {
			if row.State != "pending" {
				return reconcileIssue{409, "只有待复核记录可复核"}
			}
			var prepared bool
			if err := tx.QueryRow(ctx, "SELECT coalesce((snapshot#>'{book,authors}') ? $1,false) FROM manager_reconcile WHERE id=$2::text::bigint", p.Username, row.ID).Scan(&prepared); err != nil {
				return err
			}
			if prepared || p.Username == row.Creator || p.Username == row.Actor {
				return reconcileIssue{403, "须由录入和处理之外的其他操作员复核"}
			}
			action = "复核资金对账"
			state = "verified"
			if row.Issues > 0 {
				state = "tracked"
			}
			if in.Decision == "return" {
				state = "open"
			}
		} else {
			if row.State != "open" && row.State != "tracked" {
				return reconcileIssue{409, "当前状态不能提交处理"}
			}
			state = "pending"
		}
		return reconcileEvent(ctx, tx, row.ID, row.Version+1, state, p.Username, in.Reason, action, row.Account, row.State, row.Issues)
	})
	if err != nil {
		reconcileFail(c, err)
		return
	}
	c.JSON(200, gin.H{"state": state})
}

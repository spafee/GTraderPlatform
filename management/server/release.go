package main

import (
	"bytes"
	"context"
	"encoding/csv"
	"errors"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"google.golang.org/protobuf/proto"
	"gtrader/manager/bridge"
)

func registerRelease(g *gin.RouterGroup, a accounts) {
	r := g.Group("/release", entireScope, require("settlement.read"), require("accounts.read"), require("funds.read"), require("trades.read"))
	r.GET("", a.releases)
	r.GET("/statement", require("settlement.export"), a.releases)
	r.POST("/request", require("settlement.write"), a.releaseChange)
	r.POST("/review", require("review"), a.releaseChange)
	r.POST("/submit", require("settlement.write"), require("platform.run"), a.releaseChange)
	r.POST("/resolve", require("settlement.write"), require("platform.run"), a.releaseChange)
}

type releaseItem struct {
	Day        string           `json:"day"`
	Evidence   *bridge.Snapshot `json:"evidence"`
	State      string           `json:"state"`
	ID         string           `json:"id"`
	By         string           `json:"by"`
	Reason     string           `json:"reason"`
	Requested  *time.Time       `json:"requested"`
	Reviewer   string           `json:"reviewer"`
	ReviewNote string           `json:"reviewNote"`
	Reviewed   *time.Time       `json:"reviewed"`
	Submitter  string           `json:"submitter"`
	Submitted  *time.Time       `json:"submitted"`
	Confirmed  *time.Time       `json:"confirmed"`
	Amounts    *releaseAmounts  `json:"amounts" db:"-"`
	Verified   bool             `json:"verified" db:"-"`
}

func (a accounts) releases(c *gin.Context) {
	ctx := c.Request.Context()
	day := c.Query("day")
	focus, ok := approvalFocus(c)
	if !ok {
		return
	}
	export := strings.HasSuffix(c.FullPath(), "/statement")
	if (day != "" || export) && !opsDate(day) {
		fail(c, 400, "请核对结算日期")
		return
	}
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	var items []releaseItem
	err := pgx.BeginTxFunc(ctx, a.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		rows, err := tx.Query(ctx, `SELECT to_char(p.day,'YYYY-MM-DD'),CASE WHEN r.state='declined' THEN r.evidence ELSE p.evidence END,coalesce(r.state,p.state),coalesce(r.id::text,''),coalesce(r.requested_by,''),coalesce(r.reason,''),r.requested_at,coalesce(r.reviewer,''),coalesce(r.review_note,''),r.reviewed_at,coalesce(r.submitted_by,''),r.submitted_at,t.confirmed_at
 FROM manager_platform p LEFT JOIN LATERAL (SELECT * FROM manager_release_requests WHERE day=p.day AND ($4::bigint=0 OR id=$4) ORDER BY id DESC LIMIT 1) r ON true
 LEFT JOIN manager_release_statements t ON t.day=p.day AND r.state='confirmed'
 WHERE ($4::bigint=0 OR r.id IS NOT NULL) AND ($1::text='' OR p.day=nullif($1::text,'')::date) ORDER BY p.day DESC LIMIT $2 OFFSET $3`, day, size+1, offset, focus)
		if err != nil {
			return err
		}
		items, err = pgx.CollectRows(rows, pgx.RowToStructByPos[releaseItem])
		if err != nil {
			return err
		}
		for i := range items {
			row := &items[i]
			row.Reason = auditText(row.Reason)
			row.ReviewNote = auditText(row.ReviewNote)
			if bridge.Check(row.Evidence, row.Day) != nil {
				row.Evidence = nil
				continue
			}
			if row.State == "confirmed" {
				row.Verified, err = verifiedStatement(ctx, tx, row.Day)
			} else if row.Evidence.State == "prepared" && row.State != "unknown" {
				row.Verified, err = matchesProjection(ctx, tx, row.Day, row.Evidence)
			}
			if err != nil {
				return err
			}
			if row.Verified {
				values := amountsFor(row.Evidence)
				row.Amounts = &values
			}
		}
		if export {
			if len(items) != 1 || !items[0].Verified || items[0].State != "confirmed" {
				return errRelease
			}
			return audit(ctx, tx, actor(c).Username, "导出离线结算单", day, "核对独立消费回执", nil, gin.H{"receipt": items[0].Evidence.Receipt})
		}
		return nil
	})
	if err != nil {
		releaseFailure(c, err)
		return
	}
	if !export {
		c.JSON(200, gin.H{"items": items[:min(size, len(items))], "more": len(items) > size})
		return
	}
	row := items[0]
	var buf bytes.Buffer
	buf.WriteString("\xef\xbb\xbf")
	out := csv.NewWriter(&buf)
	_ = out.Write([]string{"模拟日", "市场", "管理展示编号", "合约", "多仓手数", "成交价跳数", "币种", "期初", "成交额", "手续费", "保证金", "权益", "可用", "代际", "截止", "独立回执", "确认时间 UTC"})
	_ = out.Write([]string{day, "SIMX", "8001012", "DEMO99", "1", "99", "USD", row.Amounts.Opening, row.Amounts.Turnover, row.Amounts.Fee, row.Amounts.Margin, row.Amounts.Equity, row.Amounts.Available, strconv.FormatUint(row.Evidence.Generation, 10), strconv.FormatUint(row.Evidence.Cutoff, 10), "'" + row.Evidence.Receipt, row.Confirmed.UTC().Format(time.RFC3339)})
	out.Flush()
	c.Header("Content-Disposition", "attachment; filename=SIMX-"+day+".csv")
	c.Data(200, "text/csv; charset=utf-8", buf.Bytes())
}
func releaseFailure(c *gin.Context, err error) {
	var pg *pgconn.PgError
	switch {
	case errors.Is(err, errRelease), errors.Is(err, pgx.ErrNoRows), errors.As(err, &pg) && (pg.Code == "23505" || pg.Code == "40001" || pg.Code == "40P01"):
		fail(c, 409, errRelease.Error())
	case errors.Is(err, errNoSource):
		fail(c, 503, errNoSource.Error())
	default:
		internal(c, err)
	}
}

type releaseCommand struct {
	Day        string `json:"day"`
	ID         string `json:"id"`
	Reason     string `json:"reason"`
	Cutoff     uint64 `json:"cutoff"`
	Generation uint64 `json:"generation"`
	Approve    *bool  `json:"approve"`
}

func lockSource(ctx context.Context, tx pgx.Tx, day string) (*bridge.Snapshot, error) {
	var ev *bridge.Snapshot
	var state string
	err := tx.QueryRow(ctx, "SELECT state,evidence FROM manager_platform WHERE day=$1 FOR UPDATE", day).Scan(&state, &ev)
	if err != nil {
		return nil, err
	}
	if bridge.Check(ev, day) != nil || ev.State != state {
		return nil, errRelease
	}
	return ev, nil
}

func (a accounts) releaseChange(c *gin.Context) {
	var req releaseCommand
	if !readBody(c, &req) {
		return
	}
	req.Reason = strings.TrimSpace(req.Reason)
	path := c.FullPath()
	create, review := strings.HasSuffix(path, "/request"), strings.HasSuffix(path, "/review")
	submit, resolve := strings.HasSuffix(path, "/submit"), strings.HasSuffix(path, "/resolve")
	id, e := strconv.ParseInt(req.ID, 10, 64)
	if !opsDate(req.Day) || !validText(req.Reason, 200) || req.Cutoff == 0 || req.Generation == 0 ||
		create && req.ID != "" || !create && (id <= 0 || e != nil) || review != (req.Approve != nil) {
		fail(c, 400, "请核对批次、截止、代际和操作原因")
		return
	}
	ctx, cancel := context.WithTimeout(c.Request.Context(), 24*time.Second)
	defer cancel()
	who := actor(c).Username
	var proof *bridge.Snapshot
	var state string
	if (submit || resolve) && platformSocket() == "" {
		releaseFailure(c, errNoSource)
		return
	}
	// Commit the delivery intent and its audit entry before making the only
	// SubmitOnce RPC. Loss of the response can never restore the approved state.
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		ev, err := lockSource(ctx, tx, req.Day)
		if err != nil {
			return err
		}
		if req.Cutoff != ev.Cutoff || req.Generation != ev.Generation {
			return errRelease
		}
		decline := review && !*req.Approve
		if !decline {
			if !resolve && ev.State != "prepared" {
				return errRelease
			}
			ok, err := matchesProjection(ctx, tx, req.Day, ev)
			if err != nil {
				return err
			}
			if !ok {
				return errRelease
			}
		}
		var prior, author, reviewer, action string
		if create {
			state, action = "pending", "申请平台离线结算"
			err = tx.QueryRow(ctx, `INSERT INTO manager_release_requests(day,evidence,requested_by,reason) VALUES($1,$2,$3,$4) RETURNING id`, req.Day, ev, who, req.Reason).Scan(&id)
		} else {
			err = tx.QueryRow(ctx, `SELECT state,requested_by,reviewer,evidence FROM manager_release_requests WHERE day=$1 AND id=$2 FOR UPDATE`, req.Day, id).Scan(&prior, &author, &reviewer, &proof)
			if err != nil {
				return err
			}
			if !decline && (bridge.Check(proof, req.Day) != nil || proof.State != "prepared" || !samePlatformProof(ev, proof)) {
				return errRelease
			}
			switch {
			case review && prior == "pending" && who != author:
				state, action = "approved", "通过离线结算复核"
				if decline {
					state, action = "declined", "驳回离线结算申请"
				}
				_, err = tx.Exec(ctx, `UPDATE manager_release_requests SET state=$2,reviewer=$3,review_note=$4,reviewed_at=clock_timestamp() WHERE id=$1`, id, state, who, req.Reason)
			case submit && prior == "approved" && reviewer != "" && who != reviewer:
				if err = releaseGrants(ctx, tx, author, "settlement.write"); err != nil {
					return err
				}
				if err = releaseGrants(ctx, tx, reviewer, "review"); err != nil {
					return err
				}
				state, action = "unknown", "登记离线结算提交意图"
				_, err = tx.Exec(ctx, `UPDATE manager_release_requests SET state='unknown',submitted_by=$2,submitted_at=clock_timestamp() WHERE id=$1`, id, who)
			case resolve && prior == "unknown":
				state, action = "unknown", "申请独立查证原结算"
			default:
				return errRelease
			}
		}
		if err != nil {
			return err
		}
		return audit(ctx, tx, who, action, req.Day, req.Reason, gin.H{"state": prior}, gin.H{"state": state, "id": id, "cutoff": ev.Cutoff, "generation": ev.Generation})
	})
	if err != nil {
		releaseFailure(c, err)
		return
	}
	if submit || resolve {
		state, err = a.completeRelease(ctx, who, req, id, proof, submit)
		if err != nil {
			releaseFailure(c, err)
			return
		}
	}
	c.JSON(200, gin.H{"state": state, "id": strconv.FormatInt(id, 10)})
}

func (a accounts) completeRelease(ctx context.Context, who string, req releaseCommand, id int64, proof *bridge.Snapshot, submit bool) (string, error) {
	conn, err := bridgeConnection()
	if err != nil {
		return "", err
	}
	defer conn.Close()
	client := bridge.NewOfflineClient(conn)
	command := &bridge.Command{Day: req.Day, Cutoff: req.Cutoff, Generation: req.Generation}
	var result *bridge.Snapshot
	if submit {
		live, e := client.Observe(ctx, &bridge.Command{Day: req.Day})
		if e != nil || !proto.Equal(live, proof) {
			return "", errNoSource
		}
		result, err = client.SubmitOnce(ctx, command)
	} else {
		result, err = client.Resolve(ctx, command)
	}
	if err != nil || bridge.Check(result, req.Day) != nil || !samePlatformProof(result, proof) || result.State == "prepared" {
		return "", errNoSource
	}
	err = pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		ev, err := lockSource(ctx, tx, req.Day)
		if err != nil {
			return err
		}
		if !samePlatformProof(ev, result) || ev.State == "confirmed" && !proto.Equal(ev, result) {
			return errRelease
		}
		ok, err := matchesProjection(ctx, tx, req.Day, result)
		if err != nil {
			return err
		}
		if !ok {
			return errRelease
		}
		tag, err := tx.Exec(ctx, "UPDATE manager_release_requests SET state=$1 WHERE id=$2 AND day=$3 AND state='unknown' AND evidence=$4::jsonb", result.State, id, req.Day, proof)
		if err != nil {
			return err
		}
		if tag.RowsAffected() != 1 {
			return errRelease
		}
		if _, err = tx.Exec(ctx, "UPDATE manager_platform SET evidence=$1,state=$2,observed_at=clock_timestamp() WHERE day=$3", result, result.State, req.Day); err != nil {
			return err
		}
		if result.State == "confirmed" {
			_, err = tx.Exec(ctx, `INSERT INTO manager_release_statements(day,market,account_id,generation,cutoff,receipt,revision,currency,opening,equity,available,margin,fee,contract,lots,price_ticks,body)
 VALUES($1,'SIMX','8001012',$2,$3,$4,$5,'USD',$6,$7,$8,$9,$10,'DEMO99',$11,$12,$13)`, req.Day, result.Generation, result.Cutoff, result.Receipt, result.Revision, result.Opening, result.Opening-result.Fee, result.Opening-result.Fee-result.Margin, result.Margin, result.Fee, result.Lots, result.Price, result)
			if err != nil {
				return err
			}
			if ok, err = verifiedStatement(ctx, tx, req.Day); err != nil || !ok {
				return errRelease
			}
		}
		return audit(ctx, tx, who, "核验独立离线结算消费结果", req.Day, req.Reason, proof, result)
	})
	return result.State, err
}

// Revocation between review and the durable intent invalidates the approval.
// A previously sent request can still be looked up by an authorized operator.
func releaseGrants(ctx context.Context, tx pgx.Tx, user, grant string) error {
	if user == "admin" {
		return nil
	}
	var active bool
	err := tx.QueryRow(ctx, `SELECT u.enabled AND NOT u.locked AND NOT u.must_change AND g.all_accounts AND
 r.permissions @> ARRAY['accounts.read','trades.read','funds.read','settlement.read',$2::text]
 FROM manager_users u JOIN manager_user_groups g ON g.name=u.group_name
 JOIN manager_roles r ON r.name=g.role_name WHERE u.username=$1 FOR SHARE OF u,g,r`, user, grant).Scan(&active)
	if err != nil {
		return err
	}
	if !active {
		return errRelease
	}
	return nil
}

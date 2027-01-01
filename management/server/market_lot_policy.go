package main

import (
	"context"
	"errors"
	"strconv"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type marketLotReceipt struct {
	ID     string `json:"id"`
	Market string `json:"market"`
	Day    string `json:"day"`
	Lots   int    `json:"lots"`
}

func (s policyService) listLotPolicy(c *gin.Context) {
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	id, err := strconv.ParseInt(c.DefaultQuery("id", "0"), 10, 64)
	market := c.Query("market")
	if err != nil || id < 0 || market != "" && !opsCode.MatchString(market) {
		fail(c, 400, "请检查市场和版本编号")
		return
	}
	var data []byte
	err = s.db.QueryRow(c.Request.Context(), `WITH filtered AS (
 SELECT * FROM manager_market_lot_policy WHERE ($1::bigint=0 OR id=$1) AND ($2='' OR market=$2)
 ), page AS (SELECT * FROM filtered ORDER BY (state='pending') DESC,id DESC LIMIT $3 OFFSET $4)
 SELECT jsonb_build_object('total',(SELECT count(*) FROM filtered),'items',coalesce(jsonb_agg(
 jsonb_build_object('id',r.id::text,'market',r.market,'day',to_char(r.day,'YYYY-MM-DD'),
 'base',r.base::text,'draft',r.draft,'prior',r.prior,'lots',r.lots,'state',r.state,'applicant',r.applicant,'reason',r.reason,
 'reviewer',r.reviewer,'note',r.note,'submittedAt',r.submitted_at,'reviewedAt',r.reviewed_at,
 'latest',r.state='approved' AND NOT EXISTS (SELECT FROM manager_market_lot_policy n WHERE n.market=r.market AND n.day=r.day AND n.id>r.id AND n.state='approved'))
 ORDER BY (r.state='pending') DESC,r.id DESC),'[]'::jsonb)) FROM page r`, id, market, size, offset).Scan(&data)
	if err != nil {
		internal(c, err)
		return
	}
	c.Data(200, "application/json; charset=utf-8", data)
}

type lotRequest struct {
	Market string `json:"market"`
	Day    string `json:"day"`
	Draft  int    `json:"draft"`
	Source string `json:"source"`
	Reason string `json:"reason"`
}

func lotDraft(ctx context.Context, tx pgx.Tx, market, day string, draft int) (int, error) {
	var lots int
	err := tx.QueryRow(ctx, `SELECT value::int FROM manager_ops_parameter WHERE market=$1 AND day=$2 AND setting='maxLots'
 AND version=$3 AND value=trunc(value) AND value BETWEEN 1 AND 999999999 FOR SHARE`, market, day, draft).Scan(&lots)
	if errors.Is(err, pgx.ErrNoRows) {
		return 0, policyIssue{409, "草稿已更新或无效，请驳回旧申请并核对最新值"}
	}
	return lots, err
}

// Market-level serialization protects the previous value shown to the
// reviewer. Future entries do not override the cap on earlier trading days.
func (s policyService) submitLotPolicy(c *gin.Context) {
	var in lotRequest
	if !readBody(c, &in) {
		return
	}
	in.Reason = strings.TrimSpace(in.Reason)
	if !opsCode.MatchString(in.Market) || !opsDate(in.Day) || !validText(in.Reason, 200) || in.Draft < 0 || in.Draft > 2147483647 || (in.Draft == 0) != (in.Source != "") {
		fail(c, 400, "请核对市场、交易日、草稿或回退版本和原因")
		return
	}
	user := actor(c).Username
	ctx := c.Request.Context()
	var id string
	err := pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		if err := lockPolicy(ctx, tx, "lot/"+in.Market); err != nil {
			return err
		}
		var base int64
		var prior, old, lots int
		var sameDay bool
		err := tx.QueryRow(ctx, `SELECT id,lots,prior,day=$2::date FROM manager_market_lot_policy
 WHERE market=$1 AND day<=$2::date AND state='approved' ORDER BY day DESC,id DESC LIMIT 1`, in.Market, in.Day).Scan(&base, &prior, &old, &sameDay)
		if err != nil && !errors.Is(err, pgx.ErrNoRows) {
			return err
		}
		if in.Draft == 0 {
			if !sameDay || in.Source != strconv.FormatInt(base, 10) {
				return policyIssue{409, "只能回退该市场当天最新通过的版本"}
			}
			lots = old
		} else {
			lots, err = lotDraft(ctx, tx, in.Market, in.Day, in.Draft)
			if err != nil {
				return err
			}
		}
		if lots == prior {
			return policyIssue{409, "该交易日已采用相同上限"}
		}
		err = tx.QueryRow(ctx, `INSERT INTO manager_market_lot_policy(market,day,draft,base,prior,lots,applicant,reason) VALUES($1,$2,$3,$4,$5,$6,$7,$8) RETURNING id::text`, in.Market, in.Day, in.Draft, base, prior, lots, user, in.Reason).Scan(&id)
		if err != nil {
			return err
		}
		return audit(ctx, tx, user, "申请市场单笔手数上限", in.Market+"/"+in.Day+"/"+id, in.Reason, gin.H{"base": base, "lots": prior}, gin.H{"lots": lots, "draft": in.Draft, "source": in.Source})
	})
	if err != nil {
		policyFail(c, err)
		return
	}
	c.JSON(200, gin.H{"id": id, "state": "pending"})
}

func (s policyService) reviewLotPolicy(c *gin.Context) {
	var in struct {
		Decision string `json:"decision"`
		Reason   string `json:"reason"`
	}
	if !readBody(c, &in) {
		return
	}
	id, err := strconv.ParseInt(c.Param("id"), 10, 64)
	in.Reason = strings.TrimSpace(in.Reason)
	if err != nil || id < 1 || in.Decision != "approved" && in.Decision != "rejected" || !validText(in.Reason, 200) {
		fail(c, 400, "请核对版本、结论和复核意见")
		return
	}
	user := actor(c).Username
	ctx := c.Request.Context()
	err = pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		var m, day, applicant, state string
		var draft, lots int
		if err := tx.QueryRow(ctx, "SELECT market FROM manager_market_lot_policy WHERE id=$1", id).Scan(&m); err != nil {
			return err
		}
		if err := lockPolicy(ctx, tx, "lot/"+m); err != nil {
			return err
		}
		if err := tx.QueryRow(ctx, `SELECT to_char(day,'YYYY-MM-DD'),draft,lots,applicant,state FROM manager_market_lot_policy WHERE id=$1 FOR UPDATE`, id).Scan(&day, &draft, &lots, &applicant, &state); err != nil {
			return err
		}
		if state != "pending" {
			return policyIssue{409, "该申请已处理"}
		}
		if applicant == user {
			return policyIssue{403, "不能复核本人的申请"}
		}
		for _, key := range []string{"reference.read", "review"} {
			if err := policyGrant(ctx, tx, user, key); err != nil {
				return err
			}
		}
		if in.Decision == "approved" {
			if err := policyGrant(ctx, tx, applicant, "reference.read"); err != nil {
				return err
			}
			if err := policyGrant(ctx, tx, applicant, "system.write"); err != nil {
				return err
			}
			if draft != 0 {
				current, e := lotDraft(ctx, tx, m, day, draft)
				if e != nil {
					return e
				}
				if current != lots {
					return policyIssue{409, "草稿值已变化，请重新核对"}
				}
			}
		}
		if _, err := tx.Exec(ctx, `UPDATE manager_market_lot_policy SET state=$2,reviewer=$3,note=$4,reviewed_at=now() WHERE id=$1`, id, in.Decision, user, in.Reason); err != nil {
			return err
		}
		return audit(ctx, tx, user, "复核市场单笔手数上限", m+"/"+day+"/"+c.Param("id"), in.Reason, nil, gin.H{"decision": in.Decision, "applicant": applicant, "lots": lots, "draft": draft})
	})
	if err != nil {
		policyFail(c, err)
		return
	}
	c.JSON(200, gin.H{"state": in.Decision})
}

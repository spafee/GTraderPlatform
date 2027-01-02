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

type marketRuleService struct {
	policyService
	setting, label string
}

func (s marketRuleService) listRules(c *gin.Context) {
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
 SELECT * FROM manager_market_rules WHERE setting=$5 AND (coalesce(cardinality($6::text[]),0)=0 OR market=ANY($6)) AND ($1::bigint=0 OR id=$1) AND ($2='' OR market=$2)
 ), page AS (SELECT * FROM filtered ORDER BY (state='pending') DESC,id DESC LIMIT $3 OFFSET $4)
 SELECT jsonb_build_object('total',(SELECT count(*) FROM filtered),'items',coalesce(jsonb_agg(
 jsonb_build_object('id',r.id::text,'market',r.market,'day',to_char(r.day,'YYYY-MM-DD'),
 'base',r.base::text,'draft',r.draft,'prior',CASE WHEN r.setting='maxLots' THEN to_jsonb(r.prior) ELSE to_jsonb(r.prior::text) END,
 'lots',CASE WHEN r.setting='maxLots' THEN r.amount END,'threshold',CASE WHEN r.setting='riskAlert' THEN r.amount::text END,'state',r.state,'applicant',r.applicant,'reason',r.reason,
 'reviewer',r.reviewer,'note',r.note,'submittedAt',r.submitted_at,'reviewedAt',r.reviewed_at,
 'latest',r.state='approved' AND NOT EXISTS (SELECT FROM manager_market_rules n WHERE n.market=r.market AND n.setting=r.setting AND n.day=r.day AND n.id>r.id AND n.state='approved'))
 ORDER BY (r.state='pending') DESC,r.id DESC),'[]'::jsonb)) FROM page r`, id, market, size, offset, s.setting, actor(c).ParameterMarkets).Scan(&data)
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

func (s marketRuleService) ruleDraft(ctx context.Context, tx pgx.Tx, market, day string, draft int) (string, error) {
	var amount string
	err := tx.QueryRow(ctx, `SELECT trim_scale(value)::text FROM manager_ops_parameter WHERE market=$1 AND day=$2 AND setting=$4 AND version=$3 AND value>0 AND
 ((setting='maxLots' AND value=trunc(value) AND value<=999999999) OR (setting='riskAlert' AND value<=100 AND value=trunc(value,8))) FOR SHARE`, market, day, draft, s.setting).Scan(&amount)
	if errors.Is(err, pgx.ErrNoRows) {
		return "", policyIssue{409, "草稿已更新或无效，请驳回旧申请并核对最新值"}
	}
	return amount, err
}

// Lock persisted scope and permission rows for the entire write. Approval
// re-checks the maker as well, since a grant can change while pending.
func parameterGrant(ctx context.Context, tx pgx.Tx, user, market, permission string) error {
	if user == "admin" {
		return nil
	}
	var allowed bool
	err := tx.QueryRow(ctx, `SELECT u.enabled AND NOT u.locked AND NOT u.must_change
 AND r.permissions @> ARRAY['reference.read',$3::text]
 AND (cardinality(g.parameter_markets)=0 OR $2::text=ANY(g.parameter_markets))
 FROM manager_users u JOIN manager_user_groups g ON u.group_name=g.name JOIN manager_roles r ON r.name=g.role_name
 WHERE u.username=$1 FOR SHARE OF u,g,r`, user, market, permission).Scan(&allowed)
	if err != nil && !errors.Is(err, pgx.ErrNoRows) {
		return err
	}
	if !allowed {
		return policyIssue{403, "操作员未获该市场参数授权"}
	}
	return nil
}

// Per-market, per-setting serialization protects the previous value shown to the
// reviewer. Future entries do not override the cap on earlier trading days.
func (s marketRuleService) submitRule(c *gin.Context) {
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
		if err := parameterGrant(ctx, tx, user, in.Market, "system.write"); err != nil {
			return err
		}
		if err := policyGrant(ctx, tx, user, "system.write"); err != nil {
			return err
		}
		if err := lockPolicy(ctx, tx, s.setting+"/"+in.Market); err != nil {
			return err
		}
		var base int64
		prior, old, amount := "0", "0", "0"
		var sameDay bool
		err := tx.QueryRow(ctx, `SELECT id,trim_scale(amount)::text,trim_scale(prior)::text,day=$2::date FROM manager_market_rules
 WHERE setting=$3 AND market=$1 AND day<=$2::date AND state='approved' ORDER BY day DESC,id DESC LIMIT 1`, in.Market, in.Day, s.setting).Scan(&base, &prior, &old, &sameDay)
		if err != nil && !errors.Is(err, pgx.ErrNoRows) {
			return err
		}
		if in.Draft == 0 {
			if !sameDay || in.Source != strconv.FormatInt(base, 10) {
				return policyIssue{409, "只能回退该市场当天最新通过的版本"}
			}
			amount = old
		} else {
			amount, err = s.ruleDraft(ctx, tx, in.Market, in.Day, in.Draft)
			if err != nil {
				return err
			}
		}
		if amount == prior {
			return policyIssue{409, "该交易日已采用相同参数值"}
		}
		err = tx.QueryRow(ctx, `INSERT INTO manager_market_rules(market,day,draft,base,prior,amount,applicant,reason,setting,apply_request) VALUES($1,$2,$3,$4,$5::text::numeric,$6::text::numeric,$7,$8,$9,NULLIF($10,'')) RETURNING id::text`, in.Market, in.Day, in.Draft, base, prior, amount, user, in.Reason, s.setting, requestID(ctx)).Scan(&id)
		if err != nil {
			return err
		}
		return audit(ctx, tx, user, "申请"+s.label, in.Market+"/"+in.Day+"/"+id, in.Reason, gin.H{"base": base, "value": prior}, gin.H{"value": amount, "draft": in.Draft, "source": in.Source})
	})
	if err != nil {
		policyFail(c, err)
		return
	}
	c.JSON(200, gin.H{"id": id, "state": "pending"})
}

func (s marketRuleService) reviewRule(c *gin.Context) {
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
		var draft int
		var amount string
		if err := tx.QueryRow(ctx, "SELECT market FROM manager_market_rules WHERE id=$1 AND setting=$2", id, s.setting).Scan(&m); err != nil {
			return err
		}
		if err := parameterGrant(ctx, tx, user, m, "review"); err != nil {
			return err
		}
		if err := lockPolicy(ctx, tx, s.setting+"/"+m); err != nil {
			return err
		}
		if err := tx.QueryRow(ctx, `SELECT to_char(day,'YYYY-MM-DD'),draft,trim_scale(amount)::text,applicant,state FROM manager_market_rules WHERE id=$1 FOR UPDATE`, id).Scan(&day, &draft, &amount, &applicant, &state); err != nil {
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
			if err := parameterGrant(ctx, tx, applicant, m, "system.write"); err != nil {
				return err
			}
			if err := policyGrant(ctx, tx, applicant, "system.write"); err != nil {
				return err
			}
			if draft != 0 {
				current, e := s.ruleDraft(ctx, tx, m, day, draft)
				if e != nil {
					return e
				}
				if current != amount {
					return policyIssue{409, "草稿值已变化，请重新核对"}
				}
			}
		}
		if _, err := tx.Exec(ctx, `UPDATE manager_market_rules SET state=$2,reviewer=$3,note=$4,reviewed_at=now(),review_request=NULLIF($5,'') WHERE id=$1`, id, in.Decision, user, in.Reason, requestID(ctx)); err != nil {
			return err
		}
		return audit(ctx, tx, user, "复核"+s.label, m+"/"+day+"/"+c.Param("id"), in.Reason, nil, gin.H{"decision": in.Decision, "applicant": applicant, "value": amount, "draft": draft})
	})
	if err != nil {
		policyFail(c, err)
		return
	}
	c.JSON(200, gin.H{"state": in.Decision})
}

package main

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

func readFundRequest(ctx context.Context, tx pgx.Tx, p principal, id string, lock bool) (fundRequest, fundPlan, error) {
	sql := "SELECT " + fundRequestFields + fundRequestScope + " AND f.id=$4::text::bigint"
	if lock {
		sql += " FOR UPDATE OF f"
	}
	rows, err := tx.Query(ctx, sql, append(p.scopeArgs(), id)...)
	if err != nil {
		return fundRequest{}, fundPlan{}, err
	}
	q, err := pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[fundRequest])
	if err != nil {
		return fundRequest{}, fundPlan{}, err
	}
	var plan fundPlan
	err = tx.QueryRow(ctx, "SELECT plan FROM manager_fund_requests WHERE id=$1::text::bigint", id).Scan(&plan)
	return q, plan, err
}

// This digest is a comparison token for a snapshot, not an authority to post.
// All balances, grants and rates are loaded again in the write transaction.
func fundDigest(values ...any) (string, error) {
	raw, err := json.Marshal(values)
	if err != nil {
		return "", err
	}
	sum := sha256.Sum256(raw)
	return hex.EncodeToString(sum[:]), nil
}

func (s fundService) submit(preview bool) gin.HandlerFunc {
	return func(c *gin.Context) {
		if !actor(c).Can("funds.write") && !actor(c).Can("funds.submit") {
			fail(c, 403, "缺少资金经办权限")
			return
		}
		var input fundInput
		if !readBody(c, &input) {
			return
		}
		if !input.valid() || (!preview && len(input.Token) != 64) {
			fail(c, 400, "请核对申请编号、资金类型、账户、金额、操作原因或预览结果")
			return
		}
		token := input.Token
		input.Token = ""
		ctx := c.Request.Context()
		user := actor(c)
		var out any
		err := pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
			key, err := fundDigest(user.Username, input)
			if err != nil {
				return err
			}
			// Serialize only callers using this exact idempotency key. Check
			// it before the preview token, which the first hold invalidates.
			if _, err := tx.Exec(ctx, "SELECT pg_advisory_xact_lock(hashtextextended($1,704))", input.ClientID); err != nil {
				return err
			}
			var id, savedKey string
			err = tx.QueryRow(ctx, "SELECT id::text,input_key FROM manager_fund_requests WHERE client_id=$1", input.ClientID).Scan(&id, &savedKey)
			if err == nil {
				if preview || savedKey != key {
					return errFundChanged
				}
				existing, _, err := readFundRequest(ctx, tx, user, id, false)
				out = existing
				return err
			}
			if !errors.Is(err, pgx.ErrNoRows) {
				return err
			}
			q, plan, err := newFundPlan(ctx, tx, user, input)
			if err != nil {
				return err
			}
			owners, err := lockFundAccounts(ctx, tx, user, q)
			if err != nil {
				return err
			}
			// A reversal inherits the original minimum approval depth, never its signatures.
			plan.TwoStage = plan.TwoStage || !user.Can("funds.write")
			q.TwoStage = plan.TwoStage
			if err = checkFundGrant(ctx, tx, user.Username, owners, "submit", q.TwoStage); err != nil {
				return err
			}
			if err = fundPolicy(ctx, tx, q, &plan, owners); err != nil {
				return err
			}
			if err = priceFundPlan(ctx, tx, &q, &plan, false); err != nil {
				return err
			}
			books, err := planBooks(ctx, tx, plan, "hold")
			if err != nil {
				return err
			}
			revision, err := fundDigest(key, q, plan, owners, books)
			if err != nil {
				return err
			}
			if preview {
				out = gin.H{"request": q, "token": revision, "hold": plan.hold()}
				return nil
			}
			if token != revision {
				return errFundChanged
			}
			err = tx.QueryRow(ctx, `INSERT INTO manager_fund_requests(client_id,input_key,day,kind,account_id,currency,amount,
                peer_id,peer_currency,peer_amount,original_id,reason,applicant,fx_rate,fx_version,plan)
                VALUES($1,$2,$3,$4,$5,$6,$7::text::numeric,$8,$9,$10::text::numeric,nullif($11,'')::bigint,$12,$13,
                nullif($14,'')::numeric,nullif($15::bigint,0),$16) RETURNING id::text`,
				q.ClientID, key, q.Day, q.Kind, q.Account, q.Currency, q.Amount, q.Peer, q.PeerCurrency, q.PeerAmount, q.OriginalID,
				q.Reason, user.Username, q.FXRate, q.FXVersion, plan).Scan(&q.ID)
			if err != nil {
				return err
			}
			if err = postFundEvent(ctx, tx, user.Username, q, plan, books, "hold"); err != nil {
				return err
			}
			saved, _, err := readFundRequest(ctx, tx, user, q.ID, false)
			if err != nil {
				return err
			}
			out = saved
			return audit(ctx, tx, user.Username, "提交资金申请", q.ID, q.Reason, nil, saved)
		})
		if err != nil {
			fundFailure(c, err)
			return
		}
		c.JSON(200, out)
	}
}

// Original authority can be revoked while a transfer is pending. Do not
// complete it under the reviewer's scope alone. Rejection remains available.
func checkFundGrant(ctx context.Context, tx pgx.Tx, name string, owners map[string]account, role string, twoStage bool) error {
	if name == "admin" {
		return nil
	}
	var p principal
	err := tx.QueryRow(ctx, `SELECT r.permissions,g.all_accounts,g.account_groups,g.account_ids FROM manager_users u
        JOIN manager_user_groups g ON g.name=u.group_name JOIN manager_roles r ON r.name=g.role_name
        WHERE u.username=$1 AND u.enabled AND NOT u.locked AND NOT u.must_change FOR SHARE OF u,g,r`, name).
		Scan(&p.Permissions, &p.AllAccounts, &p.Groups, &p.Accounts)
	if errors.Is(err, pgx.ErrNoRows) {
		return errFundChanged
	}
	if err != nil {
		return err
	}
	if !p.Can("accounts.read") || !p.Can("funds.read") {
		return errFundChanged
	}
	switch role {
	case "submit":
		if !p.Can("funds.write") && !(twoStage && p.Can("funds.submit")) {
			return errFundChanged
		}
	case "review", "final":
		if !p.Can("review") || role == "final" && !p.Can("funds.final") {
			return errFundChanged
		}
	default:
		return errFundChanged
	}
	for _, a := range owners {
		if !p.includesAccount(a.ID, a.Group) {
			return errFundChanged
		}
	}
	return nil
}

// Do not hand off a hold to a stage that no other operator can resolve.
// This is an availability check only. Final authorization is checked again
// under row locks when the actual decision is made.
func fundFinalAvailable(ctx context.Context, tx pgx.Tx, q fundRequest, first string) error {
	var possible bool
	err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_users u
 LEFT JOIN manager_user_groups g ON g.name=u.group_name
 LEFT JOIN manager_roles r ON r.name=g.role_name
 WHERE u.enabled AND NOT u.locked AND NOT u.must_change AND u.username NOT IN ($1,$2)
 AND (u.username='admin' OR (
 r.permissions @> ARRAY['accounts.read','funds.read','funds.final','review']::text[]
 AND (g.all_accounts OR NOT EXISTS(SELECT FROM manager_accounts a
 WHERE a.id IN ($3,$4) AND NOT (a.group_name=ANY(g.account_groups) OR a.id=ANY(g.account_ids)))))))`, q.Applicant, first, q.Account, q.Peer).Scan(&possible)
	if err != nil {
		return err
	}
	if !possible {
		return fundError("没有覆盖本申请账户的独立终审人，请调整复核分工")
	}
	return nil
}

func (s fundService) review(c *gin.Context) {
	var in struct {
		Decision string `json:"decision"`
		Stage    string `json:"stage"`
		Reason   string `json:"reason"`
	}
	if !readBody(c, &in) {
		return
	}
	id := c.Param("id")
	in.Reason = strings.TrimSpace(in.Reason)
	if !validFundID(id) || !validText(in.Reason, 200) || (in.Decision != "approve" && in.Decision != "reject") {
		fail(c, 400, "请核对申请编号、复核结论和原因")
		return
	}
	user := actor(c)
	ctx := c.Request.Context()
	var saved fundRequest
	err := pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		q, plan, err := readFundRequest(ctx, tx, user, id, true)
		if err != nil {
			return err
		}
		if q.Applicant == user.Username {
			return errScope
		}
		// The caller must name the stage it inspected. A stale first review
		// must not become a final decision, even for an administrator.
		stage := ""
		if q.TwoStage {
			stage = "first"
			if q.FirstReviewer != "" {
				if in.Stage == "first" && q.FirstReviewer == user.Username && in.Decision == "approve" && in.Reason == q.FirstNote {
					saved = q
					return nil
				}
				stage = "final"
			}
		}
		if in.Stage != stage {
			return errFundChanged
		}
		if stage == "final" && (q.FirstReviewer == user.Username || !user.Can("funds.final")) {
			return errScope
		}
		if q.State != "pending" {
			if q.Reviewer == user.Username && q.ReviewNote == in.Reason &&
				(in.Decision == "approve" && q.State == "approved" || in.Decision == "reject" && q.State == "rejected") {
				saved = q
				return nil
			}
			return errFundChanged
		}
		owners, err := lockFundAccounts(ctx, tx, user, q)
		if err != nil {
			return err
		}
		role := "review"
		if stage == "final" {
			role = "final"
		}
		if err = checkFundGrant(ctx, tx, user.Username, owners, role, q.TwoStage); err != nil {
			return err
		}
		event, state, action := "release", "rejected", "驳回资金申请"
		if in.Decision == "approve" {
			if err = checkFundGrant(ctx, tx, q.Applicant, owners, "submit", q.TwoStage); err != nil {
				return err
			}
			if err = fundPolicy(ctx, tx, q, &plan, owners); err != nil {
				return err
			}
			if err = priceFundPlan(ctx, tx, &q, &plan, true); err != nil {
				return err
			}
			if stage == "first" {
				if err = fundFinalAvailable(ctx, tx, q, user.Username); err != nil {
					return err
				}
				_, err = tx.Exec(ctx, `UPDATE manager_fund_requests SET plan=plan||jsonb_build_object(
     'firstReviewer',$2::text,'firstNote',$3::text,'firstAt',to_char(clock_timestamp() AT TIME ZONE 'UTC','YYYY-MM-DD"T"HH24:MI:SS.US"Z"'))
     WHERE id=$1::text::bigint`, id, user.Username, in.Reason)
				if err != nil {
					return err
				}
				saved, _, err = readFundRequest(ctx, tx, user, id, false)
				if err != nil {
					return err
				}
				return audit(ctx, tx, user.Username, "初审通过资金申请", id, in.Reason, q, saved)
			}
			if stage == "final" {
				if err = checkFundGrant(ctx, tx, q.FirstReviewer, owners, "review", true); err != nil {
					return err
				}
			}
			event, state, action = "post", "approved", "通过资金申请"
		}
		books, err := planBooks(ctx, tx, plan, event)
		if err != nil {
			return err
		}
		if err = postFundEvent(ctx, tx, user.Username, q, plan, books, event); err != nil {
			return err
		}
		_, err = tx.Exec(ctx, `UPDATE manager_fund_requests SET state=$2,reviewer=$3,review_note=$4,reviewed_at=clock_timestamp()
            WHERE id=$1::text::bigint`, q.ID, state, user.Username, in.Reason)
		if err != nil {
			return err
		}
		saved, _, err = readFundRequest(ctx, tx, user, id, false)
		if err != nil {
			return err
		}
		return audit(ctx, tx, user.Username, action, id, in.Reason, q, saved)
	})
	if err != nil {
		fundFailure(c, err)
		return
	}
	c.JSON(200, saved)
}

package main

import (
	"context"
	"errors"
	"slices"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type trialProposal struct {
	trialInput
	Token  string `json:"token"`
	Reason string `json:"reason"`
}

func (in trialInput) checkHead(ctx context.Context, tx pgx.Tx, p principal) error {
	var approved, pending string
	err := tx.QueryRow(ctx, `SELECT coalesce(approved_id::text,''),coalesce(pending_id::text,'')
   FROM manager_settlement_heads WHERE day=$1 AND scope=$2 AND target=$3`, in.Day, in.Scope, in.Target).Scan(&approved, &pending)
	if err != nil && !errors.Is(err, pgx.ErrNoRows) {
		return err
	}
	if pending != "" || approved != in.BaseID {
		return errTrialChanged
	}
	if approved == "" {
		return nil
	}
	base, err := fetchTrial(ctx, tx, p, approved)
	if err != nil {
		return err
	}
	if base.Batch.State != "approved" || base.Batch.Day != in.Day || base.Batch.Scope != in.Scope || base.Batch.Target != in.Target {
		return errTrialChanged
	}
	if in.Kind == "correction" && !slices.ContainsFunc(base.Statement.Positions, func(x trialPosition) bool { return x.Contract == in.Contract }) {
		return trialError("只能更正原批次有持仓的合约")
	}
	return nil
}

func (s settlementService) request(preview bool) gin.HandlerFunc {
	return func(c *gin.Context) {
		var in trialProposal
		if !readBody(c, &in) {
			return
		}
		in.Reason = strings.TrimSpace(in.Reason)
		if !preview && (!validText(in.Reason, 200) || in.Token == "") {
			fail(c, 400, "请先预览并填写 1 至 200 字的操作原因")
			return
		}
		p, ctx := actor(c), c.Request.Context()
		var out any
		opts := pgx.TxOptions{IsoLevel: pgx.RepeatableRead}
		if preview {
			opts.AccessMode = pgx.ReadOnly
		}
		err := pgx.BeginTxFunc(ctx, s.db, opts, func(tx pgx.Tx) error {
			// Authorize and materialize the selected range before revealing whether
			// there is any other application targeting it.
			r, digest, err := calculateTrial(ctx, tx, p, in.trialInput)
			if err != nil {
				return err
			}
			if err = in.checkHead(ctx, tx, p); err != nil {
				return err
			}
			if preview {
				out = gin.H{"statement": r.trialStatement, "token": digest}
				return nil
			}
			if digest != in.Token {
				return errTrialChanged
			}
			var id string
			err = tx.QueryRow(ctx, `INSERT INTO manager_settlement_trials
      (day,scope,target,kind,base_id,contract,price,members,digest,statement,applicant,reason)
      VALUES($1,$2,$3,$4,NULLIF($5::text,'')::bigint,$6,$7,$8,$9,$10,$11,$12) RETURNING id::text`,
				in.Day, in.Scope, in.Target, in.Kind, in.BaseID, in.Contract, in.Price, r.members, digest, r.trialStatement, p.Username, in.Reason).Scan(&id)
			if err != nil {
				return err
			}
			changed, err := tx.Exec(ctx, `INSERT INTO manager_settlement_heads AS h(day,scope,target,pending_id)
     VALUES($1,$2,$3,$4::text::bigint) ON CONFLICT(day,scope,target) DO UPDATE SET pending_id=excluded.pending_id
     WHERE h.pending_id IS NULL AND coalesce(h.approved_id::text,'')=$5`, in.Day, in.Scope, in.Target, id, in.BaseID)
			if err != nil {
				return err
			}
			if changed.RowsAffected() != 1 {
				return errTrialChanged
			}
			saved, err := fetchTrial(ctx, tx, p, id)
			if err != nil {
				return err
			}
			out = saved.Batch
			return audit(ctx, tx, p.Username, "申请结算试算", id, in.Reason, nil, saved.Batch)
		})
		if err != nil {
			trialFail(c, err)
			return
		}
		c.JSON(200, out)
	}
}

func (s settlementService) review(c *gin.Context) {
	var input struct {
		Decision string `json:"decision"`
		Reason   string `json:"reason"`
	}
	if !readBody(c, &input) {
		return
	}
	input.Reason = strings.TrimSpace(input.Reason)
	if !validText(input.Reason, 200) || input.Decision != "approve" && input.Decision != "reject" {
		fail(c, 400, "请指定复核结论并填写 1 至 200 字的原因")
		return
	}
	p, ctx, id := actor(c), c.Request.Context(), c.Param("id")
	var out trialBatch
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		archived, err := fetchTrial(ctx, tx, p, id)
		if err != nil {
			return err
		}
		b := archived.Batch
		if b.Applicant == p.Username {
			return errScope
		}
		if b.State != "pending" {
			return errTrialChanged
		}
		// Rejection can clear a stale proposal. Approval always requires the
		// same source revisions, effective rules, prices and authorized members.
		state := "rejected"
		if input.Decision == "approve" {
			_, digest, err := calculateTrial(ctx, tx, p, b.trialInput)
			if err != nil {
				return err
			}
			if digest != archived.digest {
				return errTrialChanged
			}
			state = "approved"
		}
		result, err := tx.Exec(ctx, `UPDATE manager_settlement_heads SET
       approved_id=CASE WHEN $5::text='approved' THEN pending_id ELSE approved_id END,pending_id=NULL
       WHERE day=$1 AND scope=$2 AND target=$3 AND pending_id=$4::text::bigint`, b.Day, b.Scope, b.Target, b.ID, state)
		if err != nil {
			return err
		}
		if result.RowsAffected() != 1 {
			return errTrialChanged
		}
		_, err = tx.Exec(ctx, `INSERT INTO manager_settlement_reviews(trial_id,applicant,state,reviewer,review_note)
       VALUES($1::text::bigint,$2,$3,$4,$5)`, b.ID, b.Applicant, state, p.Username, input.Reason)
		if err != nil {
			return err
		}
		reviewed, err := fetchTrial(ctx, tx, p, id)
		if err != nil {
			return err
		}
		out = reviewed.Batch
		return audit(ctx, tx, p.Username, "复核结算试算", id, input.Reason, b, out)
	})
	if err != nil {
		trialFail(c, err)
		return
	}
	c.JSON(200, out)
}

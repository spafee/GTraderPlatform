package main

import (
	"context"
	"errors"
	"slices"
	"strconv"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
)

type deskRiskStatus struct {
	Outcome    string     `json:"outcome"`
	Reason     string     `json:"reason"`
	Account    string     `json:"account"`
	ReleasedBy string     `json:"releasedBy"`
	Result     string     `json:"result"`
	Trader     string     `json:"trader"`
	Request    string     `json:"request"`
	Line       int        `json:"line"`
	At         *time.Time `json:"at"`
}

const deskStatusSQL = `(SELECT coalesce(jsonb_agg(jsonb_build_object(
 'account',t.account_id,'releasedBy',coalesce(u.command::text,''),'result',coalesce(c.result,''),
 'outcome',coalesce(c.outcome,''),'reason',coalesce(c.admission_reason,''),
 'trader',coalesce(c.trader,''),'request',coalesce(c.request,''),'line',coalesce(c.line,0),'at',c.recorded_at)
 ORDER BY t.account_id),'[]'::jsonb)
 FROM manager_desk_risk_targets t LEFT JOIN manager_desk_risk_checks c USING(command,account_id)
 LEFT JOIN manager_desk_risk_targets u ON u.restores=t.command AND u.account_id=t.account_id WHERE t.command=r.id)`

// Restrict exactly the members seen at review. A release cannot override
// another case, change denomination, or include a hidden historical member.
func (a riskAction) deskTargets(ctx context.Context, tx pgx.Tx, p principal, s riskSnapshot, id string) error {
	if !strings.HasPrefix(a.Kind, "desk") {
		return nil
	}
	if a.Kind == "deskLoss" {
		digits, _, e := currencyRule(ctx, tx, s.Currency)
		if e != nil {
			return e
		}
		if amount, e := minorValue(a.Threshold, digits); e != nil || amount <= 0 {
			return riskInvalid("亏损限额超出该币种的金额精度或范围")
		}
	}
	ids := make([]string, 0, len(s.Members))
	for _, m := range s.Members {
		ids = append(ids, m.ID)
	}
	if a.Kind == "deskResume" {
		current := slices.Clone(ids)
		slices.Sort(current)
		args := append(append(s.args(), p.scopeArgs()...), a.Restore)
		err := tx.QueryRow(ctx, `SELECT ARRAY(SELECT t.account_id FROM manager_desk_risk_targets t WHERE t.command=r.id ORDER BY t.account_id)`+riskWhere+riskVisible+`
  AND r.id=$9::text::bigint AND r.state='approved' AND r.restore_id IS NULL
  AND NOT EXISTS(SELECT FROM manager_desk_risk_targets t WHERE t.restores=r.id)`, args...).Scan(&ids)
		if errors.Is(err, pgx.ErrNoRows) || err == nil && len(ids) == 0 {
			return riskProblem{409, "原限制不存在、已解除或不在当前范围"}
		}
		if err != nil {
			return err
		}
		if !slices.Equal(current, ids) {
			return riskProblem{409, "原限制的成员已变化，请核对范围"}
		}
	}
	if id == "" {
		return nil
	}
	tag, err := tx.Exec(ctx, `INSERT INTO manager_desk_risk_targets(command,account_id,day,currency,action,restores,loss_threshold)
 SELECT $1::text::bigint,member,$2::text::date,$3,$4,nullif($5::text,'')::bigint,nullif($7::text,'') FROM unnest($6::text[]) member`, id, s.Day, s.Currency, a.Kind, a.Restore, ids, a.Threshold)
	if err != nil {
		return err
	}
	if tag.RowsAffected() != int64(len(ids)) {
		return errHandoff
	}
	return nil
}

type deskRiskCheck struct {
	ID     string `json:"id"`
	Result string `json:"result"`
}

// The same read snapshot supplies authorizations, risk controls and funds.
// A retry of an existing request is handled before compilation.
func (q familyOrder) deskControls(ctx context.Context, tx pgx.Tx, currency string, digits int, desk *traderDesk, r *familyDecision) (string, error) {
	rows, err := tx.Query(ctx, `SELECT t.command::text,t.action,c.command IS NULL,coalesce(t.loss_threshold,'')
 FROM manager_desk_risk_targets t LEFT JOIN manager_desk_risk_checks c USING(command,account_id)
 WHERE t.day=$1::text::date AND t.currency=$2 AND t.account_id=$3
 AND NOT EXISTS(SELECT FROM manager_desk_risk_targets u WHERE u.restores=t.command AND u.account_id=t.account_id)
 AND (t.restores IS NULL OR c.command IS NULL)
 ORDER BY t.restores IS NOT NULL,t.command LIMIT 65`, q.Day, currency, q.Account)
	if err != nil {
		return "", err
	}
	defer rows.Close()
	reason := ""
	count := 0
	for rows.Next() {
		var id, action, threshold string
		var pending bool
		if err := rows.Scan(&id, &action, &pending, &threshold); err != nil {
			return "", err
		}
		count++
		if count > 64 {
			if action != "deskResume" {
				return "模拟风险限制超出单次核验上限，暂停新增委托", nil
			}
			break
		}
		result := "checked"
		switch action {
		case "deskLoss":
			if !q.closing() {
				if msg := desk.lossReason(q.Account, r.Master, currency, digits, threshold); msg != "" {
					result = "blocked"
					if reason == "" {
						reason = "模拟风险限制 #" + id + " " + msg
					}
				}
			}
		case "deskResume":
			result = "restored"
		case "deskPause", "deskCloseOnly", "deskNoBuy", "deskNoSell":
			if action == "deskPause" || action == "deskCloseOnly" && !q.closing() || action == "deskNoBuy" && q.Direction == "buy" || action == "deskNoSell" && q.Direction == "sell" {
				result = "blocked"
				if reason == "" {
					reason = "模拟风险限制 #" + id + " 拒绝本次委托"
				}
			}
		default:
			return "", errHandoff
		}
		if pending {
			r.RiskChecks = append(r.RiskChecks, deskRiskCheck{id, result})
		}
	}
	return reason, rows.Err()
}

type riskCheckKey struct{ command, account string }
type riskCheckNotice struct {
	trader, request, result, outcome, reason string
	line                                     int
}

// Persist only the first actual check per subject. The in-memory owner
// never waits for the receipt writer. Replayed checks keep their original ID.
func (d *traderDesk) recordRisk(t bookTicket, rows []familyDecision) {
	for i, r := range rows {
		outcome := "rejected"
		if r.observed {
			outcome = "observed"
		} else if r.Token != "" {
			outcome = "admitted"
		}
		for _, check := range r.RiskChecks {
			d.pendingRisk.LoadOrStore(riskCheckKey{check.ID, r.Account}, riskCheckNotice{trader: t.key[0], request: t.key[1], result: check.Result, outcome: outcome, reason: r.Reason, line: i + 1})
		}
	}
}

func (d *traderDesk) flushRisk(ctx context.Context, db *pgxpool.Pool) error {
	var first error
	d.pendingRisk.Range(func(k, v any) bool {
		key, n := k.(riskCheckKey), v.(riskCheckNotice)
		_, err := db.Exec(ctx, `INSERT INTO manager_desk_risk_checks(command,account_id,epoch,trader,request,line,result,outcome,admission_reason)
 VALUES($1::text::bigint,$2,$3,$4,$5,$6,$7,$8,$9) ON CONFLICT(command,account_id) DO NOTHING`, key.command, key.account, d.epoch, n.trader, n.request, n.line, n.result, n.outcome, n.reason)
		if err == nil {
			d.pendingRisk.CompareAndDelete(key, n)
			return true
		}
		if first == nil {
			first = err
		}
		// Continue past independent data/constraint failures only. Stop on
		// connectivity or schema failures instead of hammering an unhealthy DB.
		var pg *pgconn.PgError
		return ctx.Err() == nil && errors.As(err, &pg) && (strings.HasPrefix(pg.Code, "22") || strings.HasPrefix(pg.Code, "23"))
	})
	return first
}

func validRestore(id string) bool {
	n, err := strconv.ParseInt(id, 10, 64)
	return err == nil && n > 0 && strconv.FormatInt(n, 10) == id
}

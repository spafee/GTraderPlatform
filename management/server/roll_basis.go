package main

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
)

const rollZone = "America/New_York"

type rollDay struct {
	Day     string `json:"day"`
	Kind    string `json:"kind"`
	Version int64  `json:"version"`
}
type rollBook struct {
	Receipt    string `json:"receipt"`
	Account    string `json:"account"`
	Equity     int64  `json:"equity,string"`
	Available  int64  `json:"available,string"`
	Margin     int64  `json:"margin,string"`
	Currency   string `json:"currency"`
	Contract   string `json:"contract"`
	Lots       int64  `json:"lots,string"`
	PriceTicks int64  `json:"priceTicks,string"`
	Revision   int64  `json:"revision"`
}

type rollClosing struct {
	rollBook
	Fee         int64     `json:"fee,string"`
	Opening     int64     `json:"opening,string"`
	Generation  int64     `json:"generation,string"`
	Cutoff      int64     `json:"cutoff,string"`
	ConfirmedAt time.Time `json:"confirmedAt"`
}

type rollBasis struct {
	Market        string       `json:"market"`
	Zone          string       `json:"zone"`
	Day           string       `json:"day"`
	Previous      string       `json:"previous"`
	Next          string       `json:"next"`
	Account       string       `json:"account"`
	AccountDay    string       `json:"accountDay"`
	SettlementDay string       `json:"settlementDay"`
	Calendar      []rollDay    `json:"calendar"`
	Active        int64        `json:"active"`
	Revision      int64        `json:"revision"`
	Effective     string       `json:"effective"`
	Opening       *rollBook    `json:"opening"`
	Closing       *rollClosing `json:"closing"`
	Platform      string       `json:"platform"`
	Verified      bool         `json:"verified"`
	Continuity    string       `json:"continuity"`
}

func (b rollBasis) block() string {
	switch {
	case b.Market != "SIMX":
		return "管理样本缺少独立平台核账与共享截止"
	case b.Next == "":
		return "交易日历缺失、不连续或下一交易日未维护"
	case !b.Verified:
		return "当前交易日缺少可核验的正式结算单，或交易核账存在未决"
	case b.Revision == 0 || b.Revision != b.Active || b.Revision != b.Closing.Revision:
		return "开账参数版本与结算凭证不一致"
	case b.Continuity != "":
		return b.Continuity
	}
	return ""
}

func (b rollBasis) key() (string, error) {
	raw, err := json.Marshal(b)
	if err != nil {
		return "", err
	}
	d := sha256.Sum256(raw)
	return hex.EncodeToString(d[:]), nil
}

func nextNatural(day string) string {
	d, _ := time.Parse(time.DateOnly, day)
	return d.AddDate(0, 0, 1).Format(time.DateOnly)
}

// Never infer a holiday from missing rows, even over weekends. A special
// session in the independent calendar is explicitly a trading day.
func (b *rollBasis) resolve() {
	expected := b.Day
	for _, c := range b.Calendar {
		if c.Day < b.Day {
			if c.Kind != "holiday" {
				b.Previous = c.Day
			}
			continue
		}
		if c.Day != expected || c.Day == b.Day && c.Kind == "holiday" {
			return
		}
		if c.Day > b.Day && c.Kind != "holiday" {
			b.Next = c.Day
			return
		}
		expected = nextNatural(expected)
	}
}

const rollBookColumns = "receipt,account_id,equity,available,margin,currency,contract,lots,price_ticks,revision"

// All writers take the same SIMX state row before consulting the source or a
// plan. The read-only screen uses one consistent snapshot without these locks.
func readRollBasis(ctx context.Context, tx pgx.Tx, market string, lock bool) (rollBasis, error) {
	b := rollBasis{Market: market, Day: tradeDay, Zone: rollZone}
	var rows pgx.Rows
	var err error
	if market == "SIMX" {
		q := "SELECT day::text,account_id,revision FROM manager_roll_state WHERE market='SIMX'"
		if lock {
			q += " FOR UPDATE"
		}
		if err = tx.QueryRow(ctx, q).Scan(&b.Day, &b.Account, &b.Active); err != nil {
			return b, err
		}
		b.AccountDay = b.Day
		rows, err = tx.Query(ctx, `SELECT day::text,kind,version FROM manager_roll_calendar WHERE
   day>=coalesce((SELECT max(day) FROM manager_roll_calendar WHERE day<$1::date AND kind<>'holiday'),$1::date)
   ORDER BY day`, b.Day)
	} else {
		code, ok := strings.CutPrefix(market, "sample:")
		if !ok || !opsCode.MatchString(code) {
			return b, pgx.ErrNoRows
		}
		if err = tx.QueryRow(ctx, "SELECT timezone FROM manager_ops_exchange WHERE code=$1", code).Scan(&b.Zone); err != nil {
			return b, err
		}
		rows, err = tx.Query(ctx, `SELECT day::text,CASE WHEN state='closed' THEN 'holiday' ELSE daytype END,version
   FROM manager_ops_calendar WHERE market=$1 AND day BETWEEN $2::date-30 AND $2::date+30 ORDER BY day`, code, b.Day)
	}
	if err != nil {
		return b, err
	}
	b.Calendar, err = pgx.CollectRows(rows, pgx.RowToStructByPos[rollDay])
	if err != nil {
		return b, err
	}
	b.resolve()
	if market != "SIMX" {
		return b, nil
	}

	if b.Next != "" {
		err = tx.QueryRow(ctx, `SELECT revision,effective::text FROM manager_roll_parameters
   WHERE effective <=$1::date ORDER BY effective DESC LIMIT 1`, b.Next).Scan(&b.Revision, &b.Effective)
		if err != nil && !errors.Is(err, pgx.ErrNoRows) {
			return b, err
		}
	}
	if b.Day != tradeDay {
		rows, err = tx.Query(ctx, "SELECT "+rollBookColumns+" FROM manager_roll_openings WHERE day=$1", b.Day)
		if err != nil {
			return b, err
		}
		open, e := pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[rollBook])
		if e == nil {
			b.Opening = &open
		} else if !errors.Is(e, pgx.ErrNoRows) {
			return b, e
		}
		b.Continuity = "次日独立交易段未证明已承接上日持仓和资金"
	}
	q := "SELECT state FROM manager_platform WHERE day=$1"
	if lock {
		q += " FOR SHARE"
	}
	err = tx.QueryRow(ctx, q, b.Day).Scan(&b.Platform)
	if errors.Is(err, pgx.ErrNoRows) {
		return b, nil
	}
	if err != nil || b.Platform != "confirmed" {
		return b, err
	}
	if lock {
		// Serialize with ingestPlatformTrade at this account and exact day.
		if _, err = tx.Exec(ctx, "SELECT pg_advisory_xact_lock(hashtextextended($1,705))", b.Account+"/"+b.Day); err != nil {
			return b, err
		}
	}
	rows, err = tx.Query(ctx, "SELECT "+rollBookColumns+",fee,opening,generation,cutoff,confirmed_at FROM manager_release_statements WHERE day=$1 AND market='SIMX' AND account_id=$2", b.Day, b.Account)
	if err != nil {
		return b, err
	}
	closeBook, err := pgx.CollectExactlyOneRow(rows, pgx.RowToStructByPos[rollClosing])
	if errors.Is(err, pgx.ErrNoRows) {
		return b, nil
	}
	if err != nil {
		return b, err
	}
	b.Verified, err = verifiedStatement(ctx, tx, b.Day)
	if err != nil || !b.Verified {
		return b, err
	}
	closeBook.ConfirmedAt = closeBook.ConfirmedAt.UTC()
	b.Closing = &closeBook
	b.SettlementDay = b.Day
	if b.Opening != nil && b.Opening.Equity != closeBook.Opening {
		b.Continuity = "当日期初资金与上日结转权益不符，持仓承接亦未核实"
	}
	if b.Next != "" {
		var occupied bool
		if err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_platform WHERE day=$1) OR
     EXISTS(SELECT FROM manager_roll_openings WHERE day=$1)`, b.Next).Scan(&occupied); err != nil {
			return b, err
		}
		if occupied {
			b.Continuity = "下一交易日已有独立采集或开账记录，不能覆盖或拼接"
		}
	}
	return b, nil
}

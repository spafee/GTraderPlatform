package main

import (
	"context"
	_ "embed"
	"errors"
	"strconv"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
)

//go:embed trade_schema.sql
var tradeSchema string

var errTradeFrame = errors.New("平台离线成交身份、内容或序号不一致")

func validTradeFrameID(value, kind, stamp string) bool {
	suffix, ok := strings.CutPrefix(value, kind+"-"+stamp+"-")
	n, err := strconv.ParseUint(suffix, 10, 64)
	return ok && err == nil && n > 0 && strconv.FormatUint(n, 10) == suffix
}

func tradeInsertError(err error) error {
	var pg *pgconn.PgError
	if errors.As(err, &pg) && pg.Code == "23505" {
		return errTradeFrame
	}
	return err
}

// The caller owns the transaction and verifies the separate platform proof.
// This narrow projection accepts only the isolated single-fill simulation.
// A replay is accepted only if the entire original frame is unchanged.
func ingestPlatformTrade(ctx context.Context, tx pgx.Tx, frame platformFrame) error {
	at, err := time.Parse(time.RFC3339Nano, frame.At)
	stamp := strings.ReplaceAll(frame.Day, "-", "")
	if err != nil || !opsDate(frame.Day) || at.Format(time.DateOnly) != frame.Day ||
		!validTradeFrameID(frame.ID, "MEM", stamp) || !validTradeFrameID(frame.Order, "O", stamp) || !validTradeFrameID(frame.Fill, "F", stamp) ||
		frame.Account != "8001012" || frame.Market != "SIMX" || frame.Product != "DEMO" || frame.Contract != "DEMO99" ||
		frame.Strategy != "MEMSIM" || frame.Side != "买开" || frame.Price != "99" || frame.Lots != 1 || frame.Cutoff <= 0 {
		return errTradeFrame
	}
	if _, err := tx.Exec(ctx, "SELECT pg_advisory_xact_lock(hashtextextended($1,705))", frame.Account+"/"+frame.Day); err != nil {
		return err
	}
	var same bool
	err = tx.QueryRow(ctx, `SELECT m.payload=$4::jsonb AND EXISTS (
            SELECT FROM manager_trade_order_facts o JOIN manager_trade_fill_facts f USING(source,day,account_id,order_id)
            WHERE o.source='platform' AND o.day=m.day AND o.account_id=m.account_id AND o.order_id=$5 AND f.fill_id=$6
              AND o.quantity=$7 AND f.quantity=o.quantity AND o.price=$8::text::numeric AND f.price=o.price
        ) FROM manager_trade_frames m WHERE m.day=$1 AND m.account_id=$2 AND m.frame_id=$3`,
		frame.Day, frame.Account, frame.ID, frame, frame.Order, frame.Fill, frame.Lots, frame.Price).Scan(&same)
	if err == nil {
		if same {
			return nil
		}
		return errTradeFrame
	}
	if !errors.Is(err, pgx.ErrNoRows) {
		return err
	}
	tag, err := tx.Exec(ctx, `INSERT INTO manager_trade_cuts(source,day,account_id,cutoff,as_of,complete,status)
        VALUES('platform',$1,$2,$3,$4,false,'partial')
        ON CONFLICT (source,day,account_id) DO UPDATE SET cutoff=excluded.cutoff,as_of=excluded.as_of
        WHERE manager_trade_cuts.cutoff<excluded.cutoff AND manager_trade_cuts.as_of<=excluded.as_of`,
		frame.Day, frame.Account, frame.Cutoff, at)
	if err != nil {
		return err
	}
	if tag.RowsAffected() != 1 {
		return errTradeFrame
	}
	if _, err := tx.Exec(ctx, `INSERT INTO manager_trade_frames(day,account_id,frame_id,cutoff,payload)
        VALUES($1,$2,$3,$4,$5)`, frame.Day, frame.Account, frame.ID, frame.Cutoff, frame); err != nil {
		return tradeInsertError(err)
	}
	if _, err := tx.Exec(ctx, `INSERT INTO manager_trade_order_facts(source,day,account_id,order_id,at,market,product,contract,
        strategy,venue,side,price,quantity,canceled,status,reason)
        VALUES('platform',$1,$2,$3,$4,$5,$6,$7,$8,'platform',$9,$10::text::numeric,$11,0,'filled','')`,
		frame.Day, frame.Account, frame.Order, at, frame.Market, frame.Product, frame.Contract, frame.Strategy, frame.Side, frame.Price, frame.Lots); err != nil {
		return tradeInsertError(err)
	}
	_, err = tx.Exec(ctx, `INSERT INTO manager_trade_fill_facts(source,day,account_id,order_id,fill_id,at,price,quantity)
        VALUES('platform',$1,$2,$3,$4,$5,$6::text::numeric,$7)`, frame.Day, frame.Account, frame.Order, frame.Fill, at, frame.Price, frame.Lots)
	return tradeInsertError(err)
}

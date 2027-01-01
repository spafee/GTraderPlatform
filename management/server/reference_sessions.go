package main

import (
	"context"
	"errors"
	"time"

	"github.com/jackc/pgx/v5"
)

func (t opsTable) checkReferences(ctx context.Context, tx pgx.Tx, f map[string]string, old *opsRecord) error {
	switch t.table {
	case "manager_ops_exchange":
		if old != nil && old.Fields["timezone"] != f["timezone"] {
			return checkMarketSchedule(ctx, tx, f["code"], f["timezone"])
		}
	case "manager_ops_productsession":
		return checkProductSession(ctx, tx, f)
	case "manager_ops_session":
		return checkNewSession(ctx, tx, f)
	}
	return nil
}

type localInterval struct{ startDay, startTime, endDay, endTime string }

func (v localInterval) resolve(zone string) (time.Time, time.Time, error) {
	start, err := marketInstant(zone, v.startDay, v.startTime)
	if err != nil {
		return time.Time{}, time.Time{}, referenceError("开始时间无效或因夏令时切换而不唯一")
	}
	end, err := marketInstant(zone, v.endDay, v.endTime)
	if err != nil {
		return time.Time{}, time.Time{}, referenceError("结束时间无效或因夏令时切换而不唯一")
	}
	if !end.After(start) {
		return time.Time{}, time.Time{}, referenceError("交易时段结束时间必须晚于开始时间")
	}
	return start, end, nil
}

const sessionCollision = referenceError("同一交易所的交易时段不可重叠，请核对起止日期和时间")

// The calendar and market are read in separate statements under the caller's
// READ COMMITTED transaction. Sessions share a lock on the calendar; the
// exchange lock serializes overlap checks with all other slots and zone edits.
// Re-query after acquiring the lock so a concurrent commit cannot be missed.
func checkNewSession(ctx context.Context, tx pgx.Tx, f map[string]string) error {
	var state, zone string
	err := tx.QueryRow(ctx, "SELECT state FROM manager_ops_calendar WHERE market=$1 AND day=$2 FOR SHARE", f["market"], f["day"]).Scan(&state)
	if errors.Is(err, pgx.ErrNoRows) {
		return referenceError("请先维护该交易所对应交易日的日历")
	}
	if err != nil {
		return err
	}
	if state == "closed" && f["phase"] != "break" {
		return referenceError("休市日只能设置休市时段")
	}
	if err = tx.QueryRow(ctx, "SELECT timezone FROM manager_ops_exchange WHERE code=$1 FOR NO KEY UPDATE", f["market"]).Scan(&zone); err != nil {
		return err
	}
	v := localInterval{f["startday"], f["starttime"], f["endday"], f["endtime"]}
	if _, _, err := v.resolve(zone); err != nil {
		return err
	}
	// With ambiguous or nonexistent endpoints rejected, local order and UTC
	// order coincide. Half-open intervals can be adjacent, even across days.
	var overlap bool
	err = tx.QueryRow(ctx, `
        SELECT EXISTS (SELECT FROM manager_ops_session
        WHERE market=$1 AND (day,slot)<>($2,$3)
          AND (startday,starttime)<($4::date,$5::text)
          AND (endday,endtime)>($6::date,$7::text))`,
		f["market"], f["day"], f["slot"], v.endDay, v.endTime, v.startDay, v.startTime).Scan(&overlap)
	if err != nil {
		return err
	}
	if overlap {
		return sessionCollision
	}
	var conflict bool
	err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_ops_productsession WHERE market=$1 AND day=$2 AND slot=$3 AND arrangement='window' AND (openat<$4 OR closeat>$5 OR $6='break'))`, f["market"], f["day"], f["slot"], v.startDay+"T"+v.startTime, v.endDay+"T"+v.endTime, f["phase"]).Scan(&conflict)
	if err != nil {
		return err
	}
	if conflict {
		return referenceError("已有品种时段超出新范围，请先调整品种时段")
	}
	return nil
}

// A timezone change must not reinterpret any existing local interval as a
// missing or repeated time. Check the whole market before persisting it.
func checkMarketSchedule(ctx context.Context, tx pgx.Tx, market, zone string) error {
	rows, err := tx.Query(ctx, `
        SELECT to_char(startday,'YYYY-MM-DD'),starttime,to_char(endday,'YYYY-MM-DD'),endtime
        FROM manager_ops_session WHERE market=$1 ORDER BY startday,starttime`, market)
	if err != nil {
		return err
	}
	defer rows.Close()
	var lastEnd time.Time
	for rows.Next() {
		var v localInterval
		if err := rows.Scan(&v.startDay, &v.startTime, &v.endDay, &v.endTime); err != nil {
			return err
		}
		start, end, err := v.resolve(zone)
		if err != nil {
			return err
		}
		if !lastEnd.IsZero() && start.Before(lastEnd) {
			return sessionCollision
		}
		lastEnd = end
	}
	if err = rows.Err(); err != nil {
		return err
	}
	windows, err := tx.Query(ctx, "SELECT openat,closeat FROM manager_ops_productsession WHERE market=$1 AND arrangement='window'", market)
	if err != nil {
		return err
	}
	defer windows.Close()
	for windows.Next() {
		var a, b string
		if err = windows.Scan(&a, &b); err != nil {
			return err
		}
		if _, _, err = productBounds(a, b, zone); err != nil {
			return err
		}
	}
	return windows.Err()
}

func productTime(s string) bool {
	return len(s) == 16 && s[10] == 'T' && opsDate(s[:10]) && opsClock.MatchString(s[11:])
}

func productBounds(a, b, zone string) (time.Time, time.Time, error) {
	if !productTime(a) || !productTime(b) {
		return time.Time{}, time.Time{}, referenceError("品种时段格式应为 YYYY-MM-DDTHH:MM")
	}
	return (localInterval{a[:10], a[11:], b[:10], b[11:]}).resolve(zone)
}

// Serialize with edits of the parent slot and its time zone. The product
// cannot change the trading day, reopen a break, or extend exchange hours.
func checkProductSession(ctx context.Context, tx pgx.Tx, f map[string]string) error {
	var lo, hi, phase, zone string
	err := tx.QueryRow(ctx, `SELECT to_char(s.startday,'YYYY-MM-DD')||'T'||s.starttime,to_char(s.endday,'YYYY-MM-DD')||'T'||s.endtime,s.phase
 FROM manager_ops_session s JOIN manager_ops_product p ON s.market=p.market
 WHERE s.market=$1 AND s.day=$2 AND s.slot=$3 AND p.code=$4 FOR SHARE OF s`, f["market"], f["day"], f["slot"], f["product"]).Scan(&lo, &hi, &phase)
	if errors.Is(err, pgx.ErrNoRows) {
		return referenceError("品种须属于所选市场，且交易日和时段代码须已登记")
	}
	if err != nil || f["arrangement"] != "window" {
		return err
	}
	if err = tx.QueryRow(ctx, "SELECT timezone FROM manager_ops_exchange WHERE code=$1 FOR SHARE", f["market"]).Scan(&zone); err != nil {
		return err
	}
	if phase == "break" || f["openat"] < lo || f["closeat"] > hi {
		return referenceError("品种时段须在市场交易时段内，不能占用休息时段")
	}
	_, _, err = productBounds(f["openat"], f["closeat"], zone)
	return err
}

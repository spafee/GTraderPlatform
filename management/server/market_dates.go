package main

import (
	"context"
	"errors"
	"time"

	"github.com/jackc/pgx/v5"
)

type marketDates struct {
	Market string `json:"market"`
	Zone   string `json:"zone"`
	Day    string `json:"day"`
	Next   string `json:"next"`
}

type pointPlan struct {
	Mode   string `json:"mode"`
	Clock  string `json:"clock"`
	Offset int    `json:"offset"`
}

type dayPlan struct {
	Cutoff  pointPlan `json:"cutoff"`
	Roll    pointPlan `json:"roll"`
	Settle  pointPlan `json:"settle"`
	Publish pointPlan `json:"publish"`
}

// Number all listed days before pairing open sessions. The distance between
// two open sessions must equal the number of calendar rows separating them.
// A missing Saturday is a gap, even if the following Monday is open.
const scheduleCalendar = `
WITH markets AS (
    SELECT code, timezone FROM manager_ops_exchange WHERE code <> 'SIMX'
    UNION ALL SELECT 'SIMX', $1::text
), calendar AS (
    SELECT market, day, state='open' AS opened FROM manager_ops_calendar WHERE market <> 'SIMX'
    UNION ALL SELECT 'SIMX', day, kind <> 'holiday' FROM manager_roll_calendar
), listed AS (
    SELECT market, day, opened, row_number() OVER (PARTITION BY market ORDER BY day) AS pos
    FROM calendar WHERE ($2::text IS NULL OR market=$2) AND ($3::date IS NULL OR day >= $3)
), pairs AS (
    SELECT market, day, lead(day) OVER w AS following, lead(pos) OVER w - pos AS distance
    FROM listed WHERE opened WINDOW w AS (PARTITION BY market ORDER BY day)
), first_pair AS (
    SELECT DISTINCT ON (market) market, day, following FROM pairs
    WHERE following-day=distance AND ($3::date IS NULL OR day=$3) ORDER BY market, day
)
SELECT m.code, m.timezone, coalesce(to_char(p.day,'YYYY-MM-DD'),''),
       coalesce(to_char(p.following,'YYYY-MM-DD'),'')
FROM markets m LEFT JOIN first_pair p ON p.market=m.code
WHERE $2::text IS NULL OR m.code=$2 ORDER BY m.code`

// A default pair is only a suggestion for the form. Re-read the exact day
// under the caller's snapshot whenever approving or executing a schedule.
func scheduleMarkets(ctx context.Context, tx pgx.Tx) ([]marketDates, error) {
	rows, err := tx.Query(ctx, scheduleCalendar, rollZone, nil, nil)
	if err != nil {
		return nil, err
	}
	return pgx.CollectRows(rows, pgx.RowToStructByPos[marketDates])
}

func scheduleDates(ctx context.Context, tx pgx.Tx, market, day string) (marketDates, error) {
	if !opsCode.MatchString(market) || !opsDate(day) {
		return marketDates{}, rollIssue{400, "请核对市场和交易日"}
	}
	venue, err := physicalMarket(ctx, tx, market)
	if err != nil {
		return marketDates{}, err
	}
	var d marketDates
	err = tx.QueryRow(ctx, scheduleCalendar, rollZone, venue, day).Scan(&d.Market, &d.Zone, &d.Day, &d.Next)
	if errors.Is(err, pgx.ErrNoRows) {
		return marketDates{}, rollIssue{400, "市场尚未维护"}
	}
	if err != nil {
		return marketDates{}, err
	}
	if d.Day != day || !opsDate(d.Next) || d.Next <= day {
		return marketDates{}, rollIssue{400, "该日未开市、市场日历不连续或缺少下一开市日"}
	}
	if _, err = time.LoadLocation(d.Zone); err != nil || d.Zone == "" || d.Zone == "Local" {
		return marketDates{}, rollIssue{400, "请先核对市场时区"}
	}
	d.Market = market
	return d, nil
}

// Offsets count local calendar days, including weekends and DST changes.
// Manual actions and immediate publication have no scheduled instant.
func scheduleInstants(d marketDates, p dayPlan) (map[string]time.Time, error) {
	day, err := time.Parse(time.DateOnly, d.Day)
	if err != nil || day.Year() < 1 {
		return nil, rollIssue{400, "请核对交易日"}
	}
	at := make(map[string]time.Time, 4)
	for _, item := range []struct {
		key, label string
		point      pointPlan
	}{
		{"cutoff", "结算截止", p.Cutoff}, {"roll", "日切", p.Roll},
		{"settle", "开始结算", p.Settle}, {"publish", "结算上场", p.Publish},
	} {
		point := item.point
		if point.Mode == "manual" || item.key == "publish" && point.Mode == "immediate" {
			if point.Clock != "" || point.Offset != 0 {
				return nil, rollIssue{400, item.label + "未选择定时，请清除执行时间和日期偏移"}
			}
			continue
		}
		if point.Mode != "timed" || point.Offset < -1 || point.Offset > 1 || !opsClock.MatchString(point.Clock) {
			return nil, rollIssue{400, "请核对" + item.label + "的模式、日期偏移及时间（HH:mm）"}
		}
		localDay := day.AddDate(0, 0, point.Offset).Format(time.DateOnly)
		when, err := marketInstant(d.Zone, localDay, point.Clock)
		if err != nil {
			return nil, rollIssue{400, item.label + "的当地时间不存在或不唯一，请核对市场时区及夏令时"}
		}
		at[item.key] = when
	}
	for _, edge := range []struct{ before, after, reason string }{
		{"cutoff", "roll", "日切不得早于结算截止"},
		{"cutoff", "settle", "开始结算不得早于结算截止"},
		{"cutoff", "publish", "结算上场不得早于结算截止"},
		{"settle", "publish", "结算上场不得早于开始结算"},
	} {
		start, scheduled := at[edge.before]
		if end, ok := at[edge.after]; scheduled && ok && end.Before(start) {
			return nil, rollIssue{400, edge.reason}
		}
	}
	return at, nil
}

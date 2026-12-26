package main

import (
	"context"
	"errors"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

var errWallClock = errors.New("当地时间不存在或夏令时切换导致时间不唯一")

// Parse a local wall clock without accepting Go's automatic adjustment over
// skipped minutes or choosing one of two offsets on a repeated wall clock.
func marketInstant(zone, day, clock string) (time.Time, error) {
	if zone == "" || zone == "Local" || !opsDate(day) {
		return time.Time{}, errWallClock
	}
	loc, err := time.LoadLocation(zone)
	if err != nil {
		return time.Time{}, errWallClock
	}
	raw := day + " " + clock
	const layout = "2006-01-02 15:04"
	wall, err := time.Parse(layout, raw)
	if err != nil || wall.Format(layout) != raw {
		return time.Time{}, errWallClock
	}
	// Iterate offset intervals surrounding the local date. This also handles
	// 30-minute DST changes and dates skipped at the international date line.
	var match time.Time
	found := false
	limit := wall.Add(36 * time.Hour)
	for probe := wall.Add(-36 * time.Hour); probe.Before(limit); {
		here := probe.In(loc)
		_, offset := here.Zone()
		candidate := wall.Add(-time.Duration(offset) * time.Second)
		if candidate.In(loc).Format(layout) == raw {
			if found && !candidate.Equal(match) {
				return time.Time{}, errWallClock
			}
			match = candidate
			found = true
		}
		_, end := here.ZoneBounds()
		if end.IsZero() || !end.After(probe) {
			break
		}
		probe = end
	}
	if !found {
		return time.Time{}, errWallClock
	}
	return match.UTC(), nil
}

// Calendar interpretation is a read-only simulation. The caller supplies an
// absolute instant. A slot's assigned business day can differ from the local
// natural date, especially before weekends and holidays.
type marketClockResult struct {
	Market     string  `json:"market"`
	Timezone   string  `json:"timezone"`
	UTC        string  `json:"utc"`
	Local      string  `json:"local"`
	Natural    string  `json:"naturalDay"`
	TradingDay *string `json:"tradingDay"`
	Previous   *string `json:"previous"`
	Next       *string `json:"next"`
	Schedule   string  `json:"schedule"`
	DayType    string  `json:"dayType"`
	Phase      string  `json:"phase"`
	Slot       string  `json:"slot"`
	State      string  `json:"state"`
}

func (a accounts) marketClock(c *gin.Context) {
	market := c.Query("market")
	at, err := time.Parse(time.RFC3339, c.Query("at"))
	if !opsCode.MatchString(market) || err != nil || at.Year() < 1 || at.Year() > 9999 {
		fail(c, 400, "请选择市场，并指定带时区的查询时刻")
		return
	}
	ctx := c.Request.Context()
	var out marketClockResult
	err = pgx.BeginTxFunc(ctx, a.db, pgx.TxOptions{AccessMode: pgx.ReadOnly, IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		return resolveMarketClock(ctx, tx, market, at, &out)
	})
	switch {
	case errors.Is(err, pgx.ErrNoRows):
		fail(c, 404, "交易所不存在")
	case errors.Is(err, errWallClock):
		fail(c, 409, "交易时段存在冲突或时间不唯一，请检查市场时区及日历")
	case err != nil:
		internal(c, err)
	default:
		c.JSON(200, out)
	}
}

// Resolve against the caller's snapshot so a concurrent edit cannot move a
// permission check into a different session after its calendar was read.
func resolveMarketClock(ctx context.Context, tx pgx.Tx, market string, at time.Time, out *marketClockResult) error {
	*out = marketClockResult{Market: market, UTC: at.UTC().Format(time.RFC3339Nano), State: "missing"}
	if err := tx.QueryRow(ctx, "SELECT timezone FROM manager_ops_exchange WHERE code=$1", market).Scan(&out.Timezone); err != nil {
		return err
	}
	loc, err := time.LoadLocation(out.Timezone)
	if err != nil || out.Timezone == "" || out.Timezone == "Local" {
		return errWallClock
	}
	out.Local = at.In(loc).Format(time.RFC3339Nano)
	out.Natural = at.In(loc).Format(time.DateOnly)
	rows, err := tx.Query(ctx, `SELECT to_char(day,'YYYY-MM-DD'),slot,phase,to_char(startday,'YYYY-MM-DD'),starttime,
         to_char(endday,'YYYY-MM-DD'),endtime FROM manager_ops_session
         WHERE market=$1 AND $2::date BETWEEN startday AND endday`, market, out.Natural)
	if err != nil {
		return err
	}
	defer rows.Close()
	anchor := out.Natural
	for rows.Next() {
		var owner, slot, phase, sd, st, ed, et string
		if err := rows.Scan(&owner, &slot, &phase, &sd, &st, &ed, &et); err != nil {
			return err
		}
		start, e1 := marketInstant(out.Timezone, sd, st)
		end, e2 := marketInstant(out.Timezone, ed, et)
		if e1 != nil || e2 != nil || !end.After(start) {
			return errWallClock
		}
		if at.Before(start) || !at.Before(end) {
			continue
		}
		if out.Slot != "" {
			return errWallClock
		}
		anchor, out.Slot, out.Phase = owner, slot, phase
	}
	if err = rows.Err(); err != nil {
		return err
	}
	// Nearest listed open days are for navigation only. A gap does not
	// authorize a day roll or imply that an unlisted day is a holiday.
	err = tx.QueryRow(ctx, `
          SELECT coalesce(max(state) FILTER(WHERE day=$2::date),''),
          coalesce(max(daytype) FILTER(WHERE day=$2::date),''),
          to_char(max(day) FILTER(WHERE day<$2::date AND state='open'),'YYYY-MM-DD'),
          to_char(min(day) FILTER(WHERE day>$2::date AND state='open'),'YYYY-MM-DD')
          FROM manager_ops_calendar WHERE market=$1`, market, anchor).
		Scan(&out.Schedule, &out.DayType, &out.Previous, &out.Next)
	if err != nil {
		return err
	}
	switch {
	case out.Schedule == "closed":
		out.State = "closed"
	case out.Schedule == "open" && out.Slot == "":
		out.State = "outside"
	case out.Schedule == "open":
		out.TradingDay = &anchor
		if out.Phase == "break" {
			out.State = "break"
		} else {
			out.State = "session"
		}
	}
	return nil
}

package main

import (
	"context"
	"errors"
	"fmt"
	"runtime/metrics"
	"strconv"
	"time"

	"github.com/jackc/pgx/v5"
	"gtrader/manager/bridge"
)

type monitorRow struct {
	Name   string `json:"name"`
	Status string `json:"status"`
	Value  string `json:"value"`
	Source string `json:"source"`
}
type monitorAlert struct {
	Code     string `json:"code"`
	Severity string `json:"severity"`
	Summary  string `json:"summary"`
}
type monitorSnapshot struct {
	At        time.Time      `json:"at"`
	Heartbeat *time.Time     `json:"heartbeat"`
	Heap      uint64         `json:"heap"`
	Version   int64          `json:"version"`
	Config    policyConfig   `json:"config"`
	Rows      []monitorRow   `json:"rows"`
	Alerts    []monitorAlert `json:"alerts"`
}

func (m *monitorSnapshot) row(name, status, value, source string) {
	m.Rows = append(m.Rows, monitorRow{name, status, value, source})
}
func (m *monitorSnapshot) alert(code, severity, summary string) {
	m.Alerts = append(m.Alerts, monitorAlert{code, severity, summary})
}

// No outbound health checks. Gateway/standby liveness cannot be inferred
// from the presence of a local bridge socket or an old archive.
func readMonitor(ctx context.Context, tx pgx.Tx) (monitorSnapshot, error) {
	m := monitorSnapshot{Alerts: []monitorAlert{}}
	var err error
	m.Version, m.Config, err = currentPolicy(ctx, tx, "management")
	if err != nil {
		return m, err
	}
	start := time.Now()
	err = tx.QueryRow(ctx, `SELECT clock_timestamp(),max(at) FROM manager_monitor_samples`).Scan(&m.At, &m.Heartbeat)
	if err != nil {
		return m, err
	}
	delay := time.Since(start)
	m.row("管理服务", "ok", "本次响应正常", "Go 管理进程 · 离线")
	m.row("数据库", "ok", fmt.Sprintf("查询 %.2f ms", float64(delay.Microseconds())/1000), "PostgreSQL · 本次心跳查询耗时")
	if m.Heartbeat == nil {
		m.row("采样心跳", "missing", "尚未采样", "监控任务")
	} else {
		elapsed := m.At.Sub(*m.Heartbeat)
		status := "ok"
		if elapsed < 0 || elapsed > time.Duration(m.Config.number("heartbeatSeconds"))*time.Second {
			status = "critical"
			m.alert("heartbeat", status, "监控心跳超时或采样时间异常，请核对采样进程")
		}
		m.row("采样心跳", status, fmt.Sprintf("距本次采样 %d 秒", int64(elapsed.Seconds())), "监控任务 · 超时阈值 "+m.Config["heartbeatSeconds"]+" 秒")
	}
	sample := []metrics.Sample{{Name: "/memory/classes/heap/objects:bytes"}}
	metrics.Read(sample)
	m.Heap = sample[0].Value.Uint64()
	status := "ok"
	if m.Heap >= uint64(m.Config.number("heapMiB"))<<20 {
		status = "warning"
		m.alert("heap", status, "管理服务堆对象达到预警阈值 "+m.Config["heapMiB"]+" MiB")
	}
	m.row("管理服务内存", status, fmt.Sprintf("%.2f MiB", float64(m.Heap)/(1<<20)), "Go 堆对象 · 阈值 "+m.Config["heapMiB"]+" MiB")
	socket := "未配置可用的离线套接字"
	if platformSocket() != "" {
		socket = "已发现本地套接字，未探测连通性"
	}
	m.row("离线采集桥", "info", socket, "仅检查本机入口")
	for _, entry := range [][2]string{
		{"交易网关", "未接入网关心跳"}, {"行情网关", "未接入行情流与心跳"}, {"账户连接", "没有柜台会话回执"},
		{"实时订单处理延迟", "未接入实时链路，离线观测另列"}, {"实时订单池占用", "未接入实时容量，离线观测另列"},
		{"数据复制与主备", "无独立副本进度"}, {"交易授权", "无主备唯一授权凭据"}, {"恢复与回演", "无恢复进度凭据"},
	} {
		m.row(entry[0], "missing", "不可用", entry[1])
	}
	if err = m.platform(ctx, tx); err != nil {
		return m, err
	}
	var frozen int
	if err = tx.QueryRow(ctx, `SELECT count(*) FROM manager_roll_plans WHERE state='frozen'`).Scan(&frozen); err != nil {
		return m, err
	}
	m.row("日切冻结记录", "info", strconv.Itoa(frozen)+" 条", "SIMX · 历史执行结果")
	return m, nil
}

// Report an archive watermark only for a validated original observation.
// Consumption requires the sealed confirmation and its matching projection.
func (m *monitorSnapshot) platform(ctx context.Context, tx pgx.Tx) error {
	var unresolved, prepared int
	err := tx.QueryRow(ctx, `SELECT count(*) FILTER(WHERE state IN ('unknown','conflict','rejected')),
 count(*) FILTER(WHERE state='prepared') FROM manager_platform`).Scan(&unresolved, &prepared)
	if err != nil {
		return err
	}
	if unresolved > 0 {
		m.alert("platform", "critical", fmt.Sprintf("独立模拟有 %d 个交易日状态未知、被拒或存在冲突，保持冻结", unresolved))
	}
	if prepared > 0 {
		m.alert("prepared", "warning", fmt.Sprintf("独立模拟有 %d 个交易日尚未确认消费，保持冻结", prepared))
	}
	var day, state string
	var s *bridge.Snapshot
	var observed *time.Time
	err = tx.QueryRow(ctx, `SELECT day::text,state,evidence,observed_at FROM manager_platform ORDER BY day DESC LIMIT 1`).Scan(&day, &state, &s, &observed)
	if errors.Is(err, pgx.ErrNoRows) {
		m.row("异步归档积压", "missing", "不可用", "尚无独立模拟证据")
		m.row("结算消费者", "missing", "不可用", "尚无确认回执")
		m.row("未决冻结", "missing", "不可用", "尚无平台采集记录")
		return nil
	}
	if err != nil {
		return err
	}
	src := "SIMX · " + day
	if observed != nil {
		src += " · UTC " + observed.UTC().Format(time.DateTime)
	}
	valid := bridge.Check(s, day) == nil && observed != nil && s.State == state && (state == "prepared" || state == "confirmed")
	if valid {
		m.row("异步归档积压", "info", fmt.Sprintf("%d 条 · 截止 %d", s.Published-s.Archive, s.Cutoff), src+" · 仅该段")
	} else {
		m.row("异步归档积压", "missing", "不可用", src+" · 凭据不完整")
	}
	if valid && state == "confirmed" {
		valid, err = verifiedStatement(ctx, tx, day)
	} else if valid {
		valid, err = matchesProjection(ctx, tx, day, s)
	}
	if err != nil {
		return err
	}
	switch {
	case !valid:
		m.row("结算消费者", "critical", "未通过核验 · 冻结", src)
		m.alert("evidence", "critical", "最新独立交易日缺少一致的核账与消费凭据")
	case state == "confirmed":
		m.row("结算消费者", "ok", "已确认 · 回执 "+s.Receipt, src)
	default:
		m.row("结算消费者", "warning", "已准备 · 待确认", src)
	}
	level := "info"
	if unresolved > 0 || !valid {
		level = "critical"
	} else if prepared > 0 {
		level = "warning"
	}
	m.row("未决冻结", level, fmt.Sprintf("异常 %d 日 · 待确认 %d 日", unresolved, prepared), "独立采集状态 · 全部日期，核账仅查最新交易日")
	return nil
}

// Only display synthetic totals to sessions that also have the underlying
// business reads. The monitor worker never stores these rows in alert history.
func (m *monitorSnapshot) business(ctx context.Context, tx pgx.Tx, p principal) error {
	if p.DataProfile == "runtime" || !p.Can("accounts.read") {
		return nil
	}
	if p.Can("trades.read") {
		var pending, abnormal int
		if err := tx.QueryRow(ctx, `SELECT count(*) FILTER(WHERE status='pending'),count(*) FILTER(WHERE status='abnormal')
   FROM manager_trade_order_facts WHERE source='simulation' AND day=$1 AND status IN ('pending','abnormal')`, tradeDay).Scan(&pending, &abnormal); err != nil {
			return err
		}
		m.row("样本委托", "info", fmt.Sprintf("未决 %d 笔 · 异常 %d 笔", pending, abnormal), tradeDay+" · 仅管理样本")
	}
	if !p.Can("funds.read") {
		return nil
	}
	code := m.Config["currency"]
	digits, _, err := currencyRule(ctx, tx, code)
	if err != nil && !errors.Is(err, errCurrencyRule) {
		return err
	}
	label := tradeDay + " · 仅管理样本同币种余额"
	if err != nil || digits != m.Config.number("digits") {
		m.row("账面冻结", "missing", "币种精度已变更，请复核配置", label)
		return nil
	}
	var total *string
	var count int
	err = tx.QueryRow(ctx, `SELECT count(*),CASE WHEN bool_and(amount=trunc(amount,$3)) THEN trunc(sum(amount),$3)::text END
 FROM (SELECT frozen_margin+frozen_fee+held amount FROM manager_fund_balances WHERE currency=$1 AND day=$2) t`, code, tradeDay, digits).Scan(&count, &total)
	if err != nil {
		return err
	}
	if total == nil {
		m.row("账面冻结", "missing", code+" 不可用", label)
		return nil
	}
	m.row("账面冻结", "info", *total+" "+code, fmt.Sprintf("%s · %d 户", label, count))
	return nil
}

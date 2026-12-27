package main

import (
	"context"
	"errors"
	"regexp"
	"slices"
	"strconv"

	"github.com/jackc/pgx/v5"
)

// Single source for form definitions, compiled defaults and server-side checks.
// Only symbolic codes are accepted for offline endpoints, never addresses or
// credentials. The processor cannot route a message or connect a channel.
type policyField struct {
	Key     string   `json:"key"`
	Label   string   `json:"label"`
	Initial string   `json:"initial"`
	Min     int      `json:"min"`
	Max     int      `json:"max"`
	Unit    string   `json:"unit"`
	Options []string `json:"options,omitempty"`
}

func policyNumber(key, label string, initial, min, max int, unit string) policyField {
	return policyField{Key: key, Label: label, Initial: strconv.Itoa(initial), Min: min, Max: max, Unit: unit}
}
func policyOption(key, label string, choices ...string) policyField {
	return policyField{Key: key, Label: label, Initial: choices[0], Options: choices}
}

type policyConfig map[string]string

var policyFields = map[string][]policyField{
	"management": {
		policyOption("currency", "监控默认币种", "CNY", "USD", "EUR", "HKD", "JPY"),
		policyNumber("digits", "默认币种小数位", 2, 0, 8, "位"),
		policyNumber("heartbeatSeconds", "采样心跳超时", 180, 60, 3600, "秒"),
		policyNumber("heapMiB", "管理服务堆预警", 256, 1, 1048576, "MiB"),
		policyNumber("retainDays", "监控历史保留", 30, 1, 3650, "天"),
		policyOption("alerts", "页面告警通知", "全部告警", "仅紧急"),
	},
	"trading": {
		policyOption("accountCode", "账户编码规则", "纯数字", "前缀加数字"),
		policyNumber("accountDigits", "账户流水长度", 7, 6, 18, "位"),
		policyOption("orderCode", "订单编号规则", "交易日加流水", "交易日与分区加流水"),
		policyNumber("orderDigits", "订单流水长度", 12, 8, 18, "位"),
		policyNumber("orderTimeout", "委托超时观察", 30, 1, 3600, "秒"),
	},
	"risk": {
		{Key: "market", Label: "市场代码", Initial: "CFFEX"},
		policyNumber("riskAlert", "风险度预警线", 65, 1, 1000, "%"),
		policyNumber("maxLots", "单笔手数上限", 100, 1, 1000000000, "手"),
		policyNumber("cancelRate", "撤单率预警线", 80, 1, 100, "%"),
	},
	"settlement": {
		policyOption("priceBasis", "结算价来源", "交易所结算价", "独立核账价"),
		policyOption("currency", "结算本位币", "CNY", "USD", "EUR", "HKD", "JPY"),
		policyNumber("digits", "本位币小数位", 2, 0, 8, "位"),
		policyOption("fxBasis", "结算汇率口径", "结算汇率"),
		policyNumber("waitSeconds", "回执等待预警", 120, 1, 86400, "秒"),
	},
	"connections": {
		{Key: "counter", Label: "模拟柜台标识", Initial: "SIM"},
		{Key: "channel", Label: "交易通道标识", Initial: "OFFLINE"},
		{Key: "quoteSource", Label: "行情源标识", Initial: "SIMQUOTE"},
		{Key: "service", Label: "服务连接别名", Initial: "LOCAL"},
		policyNumber("timeout", "连接超时", 3000, 100, 60000, "毫秒"),
	},
}
var policyCode = regexp.MustCompile("^[A-Z][A-Z0-9_-]{0,23}$")

func policyDefault(domain string) policyConfig {
	cfg := policyConfig{}
	for _, f := range policyFields[domain] {
		cfg[f.Key] = f.Initial
	}
	return cfg
}
func (cfg policyConfig) number(key string) int { n, _ := strconv.Atoi(cfg[key]); return n }
func (cfg policyConfig) validate(domain string) error {
	fields := policyFields[domain]
	if len(fields) == 0 || len(cfg) != len(fields) {
		return policyIssue{400, "请核对参数类别及所有字段"}
	}
	for _, f := range fields {
		value := cfg[f.Key]
		switch {
		case f.Options != nil:
			if !slices.Contains(f.Options, value) {
				return policyIssue{400, f.Label + "选项无效"}
			}
		case f.Max > 0:
			n, err := strconv.Atoi(value)
			if err != nil || strconv.Itoa(n) != value || n < f.Min || n > f.Max {
				return policyIssue{400, f.Label + "超出范围或不是整数"}
			}
		default:
			if !policyCode.MatchString(value) {
				return policyIssue{400, f.Label + "仅支持以大写字母开头的离线代码"}
			}
		}
	}
	return nil
}

func (cfg policyConfig) check(ctx context.Context, tx pgx.Tx, domain string) error {
	if err := cfg.validate(domain); err != nil {
		return err
	}
	if code := cfg["currency"]; code != "" {
		var digits int
		err := tx.QueryRow(ctx, `SELECT digits FROM manager_ops_currency WHERE code=$1 AND digits IS NOT NULL AND rounding IS NOT NULL FOR SHARE`, code).Scan(&digits)
		if err != nil && !errors.Is(err, pgx.ErrNoRows) {
			return err
		}
		if err != nil || digits != cfg.number("digits") {
			return policyIssue{409, "币种或精度与基础资料不一致，不能发布"}
		}
	}
	if code := cfg["market"]; code != "" {
		var ok bool
		err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_ops_exchange WHERE code=$1)`, code).Scan(&ok)
		if err != nil {
			return err
		}
		if !ok {
			return policyIssue{409, "市场尚未维护"}
		}
	}
	return nil
}

type policyIssue struct {
	code    int
	message string
}

func (e policyIssue) Error() string { return e.message }

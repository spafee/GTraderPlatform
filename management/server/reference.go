package main

import (
	"fmt"
	"maps"
	"math/big"
	"net/url"
	"regexp"
	"slices"
	"strings"
	"time"
	_ "time/tzdata"
)

// The same allowlisted columns define edit forms, projections, key identity,
// exact-match filters and batch operations. No client-provided SQL identifiers.
func referenceTable(kind, label, keys, fields, order string) opsTable {
	if order == "" {
		order = "CASE WHEN lower(code)=lower($1) THEN 0 ELSE 1 END,code"
	}
	return opsTable{"manager_ops_" + kind, label, strings.Fields(keys), strings.Fields(fields), order}
}

var opsTables = map[string]opsTable{
	"region":         referenceTable("region", "国家地区", "code", "country area regulator", ""),
	"category":       referenceTable("category", "品种类别", "code", "name", ""),
	"currency":       referenceTable("currency", "币种", "code", "name digits rounding", ""),
	"exchange":       referenceTable("exchange", "交易所", "code", "name timezone region", ""),
	"productspec":    referenceTable("productspec", "品种规格", "product", "multiplier tick tradeunit", "product"),
	"product":        referenceTable("product", "品种", "code", "market name currency category", ""),
	"contract":       referenceTable("contract", "合约", "code", "product expires multiplier tick lasttrade", ""),
	"lifecycle":      referenceTable("lifecycle", "合约生命周期", "contract day", "stage note", "day DESC,contract"),
	"option":         referenceTable("option", "期权参数", "contract", "underlying strike side exercise", "contract"),
	"fx":             referenceTable("fx", "汇率", "base quote day basis", "rate", "day DESC,base,quote,basis"),
	"rule":           referenceTable("rule", "交易规则", "contract day", "minlots maxlots lowerlimit upperlimit", "day DESC,contract"),
	"price":          referenceTable("priceinput", "价格数据", "contract day", "prevclose prevsettle settlement", "day DESC,contract"),
	"mapping":        referenceTable("mapping", "柜台映射", "counter entity internal", "external", "counter,entity,internal"),
	"calendar":       referenceTable("calendar", "交易日历", "market day", "state note daytype", "day DESC,market"),
	"productsession": referenceTable("productsession", "品种时段", "market product day slot", "arrangement openat closeat", "day DESC,market,product,slot"),
	"session":        referenceTable("session", "交易时段", "market day slot", "phase startday starttime endday endtime", "day DESC,market,startday,starttime,slot"),
	"parameter":      referenceTable("parameter", "参数草稿", "market setting day", "value", "day DESC,market,setting"),
}

var opsChoices = map[string]map[string]string{
	"arrangement": {"inherit": "跟随市场", "closed": "休市", "window": "指定时段"},
	"rounding":    {"half_up": "四舍五入", "half_even": "银行家舍入", "truncate": "截断"},
	"stage":       {"listed": "上市", "suspended": "停牌", "resumed": "复牌", "expired": "到期", "delivered": "交割", "delisted": "摘牌"},
	"side":        {"call": "认购", "put": "认沽"},
	"exercise":    {"european": "欧式", "american": "美式"},
	"basis":       {"realtime": "实时快照", "settlement": "结算汇率", "legacy": "历史未分类"},
	"entity":      {"exchange": "交易所", "product": "品种", "contract": "合约"},
	"state":       {"open": "交易日", "closed": "休市"},
	"daytype":     {"workday": "工作日", "holiday": "节假日", "special": "特殊交易日"},
	"phase":       {"day": "日盘", "night": "夜盘", "auction": "集合竞价", "break": "休市"},
	"setting":     {"riskAlert": "风险度预警线", "maxLots": "单笔手数上限"},
}

type referenceError string

func (e referenceError) Error() string { return string(e) }

func (t opsTable) from(q string, filters url.Values) (string, []any, error) {
	q = strings.TrimSpace(q)
	if q != "" && !validText(q, 80) {
		return "", nil, referenceError("查询条件最多 80 个字")
	}
	args := []any{q}
	cols := t.columns()
	search := slices.Clone(cols)
	var exact []string
	for _, key := range cols {
		if labels, ok := opsChoices[key]; ok {
			// These are constants from opsChoices, never request data.
			expr := "CASE " + key
			for _, value := range slices.Sorted(maps.Keys(labels)) {
				expr += " WHEN '" + value + "' THEN '" + labels[value] + "'"
			}
			search = append(search, expr+" END")
		}
		values, ok := filters[key]
		if !ok {
			continue
		}
		if len(values) != 1 || !validText(values[0], 80) {
			return "", nil, referenceError("请为每个筛选项指定一个有效值")
		}
		args = append(args, values[0])
		exact = append(exact, fmt.Sprintf("%s=$%d", opsFieldText(key), len(args)))
	}
	where := "($1::text='' OR strpos(lower(concat_ws(' '," + strings.Join(search, ",") + ")),lower($1::text))>0)"
	if len(exact) > 0 {
		where += " AND " + strings.Join(exact, " AND ")
	}
	return " FROM " + t.table + " WHERE " + where, args, nil
}

var (
	opsCode        = regexp.MustCompile(`^[A-Z][A-Z0-9._-]{0,23}$`)
	opsExternal    = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._-]{0,47}$`)
	opsCurrency    = regexp.MustCompile(`^[A-Z]{3}$`)
	opsPositiveInt = regexp.MustCompile(`^[1-9][0-9]{0,8}$`)
	opsDecimal     = regexp.MustCompile(`^(0|[1-9][0-9]{0,9})(\.[0-9]{1,8})?$`)
	opsClock       = regexp.MustCompile(`^([01][0-9]|2[0-3]):[0-5][0-9]$`)
)

func isOpsDate(key string) bool {
	return key == "day" || key == "expires" || key == "lasttrade" || key == "startday" || key == "endday"
}

func opsDate(value string) bool {
	d, err := time.Parse("2006-01-02", value)
	return err == nil && d.Year() > 0
}

// Only the original six-table API may omit its new classification fields.
// In particular a missing FX basis always means unclassified legacy history.
func (t opsTable) defaults(f map[string]string) {
	var key, value string
	switch t.table {
	case "manager_ops_contract":
		key, value = "lasttrade", ""
	case "manager_ops_exchange":
		key, value = "region", "UNKNOWN"
	case "manager_ops_product":
		key, value = "category", "UNKNOWN"
	case "manager_ops_fx":
		key, value = "basis", "legacy"
	case "manager_ops_calendar":
		key, value = "daytype", "workday"
		if strings.TrimSpace(f["state"]) == "closed" {
			value = "holiday"
		}
	}
	if _, ok := f[key]; !ok && key != "" && f != nil {
		f[key] = value
	}
}

func (t opsTable) validate(ch *opsChange) string {
	f := ch.Fields
	if t.table == "manager_ops_contract" && ch.Version > 0 {
		if _, ok := f["lasttrade"]; !ok {
			return "请使用新版合约模板，明确填写最后交易日或留空"
		}
	}
	t.defaults(f)
	cols := t.columns()
	if len(f) != len(cols) {
		return "请核对字段及其数量"
	}
	ch.Reason = strings.TrimSpace(ch.Reason)
	if !validText(ch.Reason, 200) {
		return "变更原因应为 1 至 200 个字"
	}
	for _, key := range cols {
		raw, ok := f[key]
		v := strings.TrimSpace(raw)
		if key == "lasttrade" && ok && v == "" {
			f[key] = ""
			continue
		}
		if key == "openat" || key == "closeat" {
			if !ok || (f["arrangement"] == "window" && !productTime(v)) || (f["arrangement"] != "window" && v != "") {
				return "指定时段须填写当地起止日期和时间，跟随市场或休市时请留空"
			}
			f[key] = v
			continue
		}
		if !ok || ((key != "note" || v != "") && !validText(v, 80)) {
			return "请填写必填项，每项最多 80 个字"
		}
		f[key] = v
		if labels, enum := opsChoices[key]; enum && labels[v] == "" {
			return "请从有效的选项中选择"
		}
		if isOpsDate(key) && !opsDate(v) {
			return "请填写有效的日历日期"
		}
		if key == "code" && t.table == "manager_ops_currency" {
			key = "currency"
		}
		switch key {
		case "code", "market", "product", "region", "category", "underlying", "contract", "counter", "internal", "slot":
			if !opsCode.MatchString(v) {
				return "代码应以大写字母开头，限 24 个字符，可含数字、点、下划线和短横线"
			}
		case "external":
			if !opsExternal.MatchString(v) {
				return "外部代码应以字母或数字开头，限 48 个字符，可含点、下划线和短横线"
			}
		case "base", "quote", "currency":
			if !opsCurrency.MatchString(v) {
				return "币种代码应为三个大写字母"
			}
		case "digits":
			if len(v) != 1 || v[0] < '0' || v[0] > '8' {
				return "币种精度应为 0 至 8 位"
			}
		case "timezone":
			if _, err := time.LoadLocation(v); err != nil || v == "Local" {
				return "请填写有效的 IANA 时区"
			}
		case "starttime", "endtime":
			if !opsClock.MatchString(v) {
				return "请按 HH:MM 填写当地时间"
			}
		case "tradeunit":
			if !validText(v, 40) {
				return "请填写交易单位，最多40个字"
			}
		case "multiplier", "minlots", "maxlots", "value", "rate", "tick", "strike", "lowerlimit", "upperlimit", "prevclose", "prevsettle", "settlement":
			if key == "multiplier" || key == "minlots" || key == "maxlots" || (key == "value" && f["setting"] == "maxLots") {
				if !opsPositiveInt.MatchString(v) {
					return "乘数或手数应为不超过 9 位的正整数"
				}
				continue
			}
			if !opsDecimal.MatchString(v) {
				return "请输入正数，整数最多 10 位，小数最多 8 位"
			}
			n, ok := new(big.Rat).SetString(v)
			if !ok || n.Sign() <= 0 {
				return "数值必须大于零"
			}
			if key == "value" && n.Cmp(big.NewRat(100, 1)) > 0 {
				return "风险度预警线不可超过 100%"
			}
		}
	}
	switch t.table {
	case "manager_ops_contract":
		if f["lasttrade"] > f["expires"] {
			return "最后交易日不能晚于到期日"
		}
	case "manager_ops_fx":
		if f["base"] == f["quote"] {
			return "基准币种与报价币种不能相同"
		}
	case "manager_ops_calendar":
		if f["daytype"] != "special" && ((f["daytype"] == "workday") != (f["state"] == "open")) {
			return "工作日应开市，节假日应休市，请核对交易安排"
		}
	case "manager_ops_option":
		if f["underlying"] == f["contract"] {
			return "标的合约不能是期权合约自身"
		}
	case "manager_ops_rule":
		cmp := func(a, b string) int {
			x, _ := new(big.Rat).SetString(f[a])
			y, _ := new(big.Rat).SetString(f[b])
			return x.Cmp(y)
		}
		if cmp("minlots", "maxlots") > 0 || cmp("lowerlimit", "upperlimit") >= 0 {
			return "最小手数不得大于最大手数，跌停价须低于涨停价"
		}
	}
	return ""
}

package main

import (
	"context"
	_ "embed"
	"errors"
	"regexp"
	"sort"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

//go:embed portfolio.sql
var portfolioSchema string
var streamPattern = regexp.MustCompile("^PF-[1-9][0-9]{0,18}$")

// The routing key is opaque. Venue, tariff, calendar and instrument data
// always come from the physical exchange. In particular a client cannot
// change the physical market of an existing simulation owner.
func physicalMarket(ctx context.Context, tx pgx.Tx, key string) (string, error) {
	if !streamPattern.MatchString(key) {
		return key, nil
	}
	var market string
	err := tx.QueryRow(ctx, "SELECT market FROM manager_portfolio WHERE stream=$1", key).Scan(&market)
	if errors.Is(err, pgx.ErrNoRows) {
		return key, nil
	}
	return market, err
}

type portfolioBinding struct {
	Market     string `json:"market"`
	Account    string `json:"account"`
	Contract   string `json:"contract"`
	Allocation string `json:"allocation"`
}

const portfolioLimit = 200

func (s scheduleService) registerPortfolio(c *gin.Context) {
	var in struct {
		Items  []portfolioBinding
		Reason string
	}
	if !readBody(c, &in) {
		return
	}
	if !validText(in.Reason, 200) || len(in.Items) < 1 || len(in.Items) > portfolioLimit {
		fail(c, 400, "请填写登记原因及 1 至 200 条组合账簿")
		return
	}
	ids := make([]string, len(in.Items))
	order := make([]int, len(ids))
	for i, b := range in.Items {
		if !opsCode.MatchString(b.Market) || !opsCode.MatchString(b.Contract) || !idPattern.MatchString(b.Account) || strings.Trim(b.Account, "0") == "" || !opsDecimal.MatchString(b.Allocation) || rateNumber(b.Allocation).Sign() <= 0 {
			fail(c, 400, "请核对市场、账户、合约和分配资金")
			return
		}
		order[i] = i
	}
	// All competing registrations acquire account locks in the same order.
	sort.SliceStable(order, func(i, j int) bool { return in.Items[order[i]].Account < in.Items[order[j]].Account })
	ctx := c.Request.Context()
	user := actor(c).Username
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		if err := checkOperator(ctx, tx, user, "settlement.write", "platform.run"); err != nil {
			return err
		}
		for _, i := range order {
			id, e := registerStream(ctx, tx, in.Items[i], user, in.Reason)
			if e != nil {
				return e
			}
			ids[i] = id
		}
		return nil
	})
	if err != nil {
		rollFail(c, err)
		return
	}
	c.JSON(200, gin.H{"streams": ids})
}

// Serialize admission to whole-account and split-account modes on the same
// unique row. Concurrent repeatable-read snapshots must never both commit.
func claimBookMode(ctx context.Context, tx pgx.Tx, account string, split bool) error {
	tag, err := tx.Exec(ctx, `INSERT INTO manager_book_modes(account_id,portfolio) VALUES($1,$2)
 ON CONFLICT(account_id) DO UPDATE SET portfolio=excluded.portfolio
 WHERE manager_book_modes.portfolio=excluded.portfolio`, account, split)
	if err != nil {
		return err
	}
	if tag.RowsAffected() != 1 {
		return dailyError("同一账户不能重复分配给全额账簿及组合账簿")
	}
	return nil
}
func registerStream(ctx context.Context, tx pgx.Tx, b portfolioBinding, user, reason string) (string, error) {
	var product, ccy, available, level string
	var digits int
	err := tx.QueryRow(ctx, `SELECT p.code,p.currency,f.available::text,u.digits,a.level
 FROM manager_ops_contract c JOIN manager_ops_product p ON p.code=c.product
 JOIN manager_ops_currency u ON u.code=p.currency AND u.digits IS NOT NULL
 JOIN manager_accounts a ON a.id=$2 AND a.status='正常'
 JOIN manager_fund_balances f ON f.account_id=a.id AND f.currency=p.currency
 WHERE c.code=$3 AND p.market=$1 AND NOT EXISTS(SELECT FROM manager_ops_option WHERE contract=c.code)
 FOR SHARE OF c,p,u,a FOR UPDATE OF f`, b.Market, b.Account, b.Contract).Scan(&product, &ccy, &available, &digits, &level)
	if errors.Is(err, pgx.ErrNoRows) {
		return "", dailyError("请核对正常账户、同币种资金、市场和期货合约")
	}
	if err != nil {
		return "", err
	}
	route, err := resolveMarket(ctx, tx, b.Account, b.Market)
	if err != nil {
		return "", err
	}
	if !route.Managed && (level == "主账户" || level == "子账户") {
		return "", dailyError("开立主子结算账簿前请配置市场路由")
	}
	if route.Managed && route.CloseOnly {
		return "", dailyError("本户或上级主账户只允许平仓")
	}
	if route.Managed && route.Denial != "" {
		return "", dailyError(route.Denial)
	}
	units, err := minorValue(b.Allocation, digits)
	if err != nil || units <= 0 || rateNumber(b.Allocation).Cmp(rateNumber(available)) > 0 {
		return "", dailyError("可用资金不足或分配金额不符合币种精度")
	}
	if err = claimBookMode(ctx, tx, b.Account, true); err != nil {
		return "", err
	}
	// Pin the initial ceiling once. Later increases in sample cash cannot
	// silently fund additional owners. Also enforce the current lower amount.
	tag, err := tx.Exec(ctx, `INSERT INTO manager_portfolio_funds AS b(account_id,currency,digits,ceiling,reserved)
 VALUES($1,$2,$3,$4::text::numeric,$5::text::numeric)
 ON CONFLICT(account_id,currency) DO UPDATE SET reserved=b.reserved+excluded.reserved
 WHERE b.digits=excluded.digits AND b.reserved+excluded.reserved<=least(b.ceiling,excluded.ceiling)`, b.Account, ccy, digits, available, b.Allocation)
	if err != nil {
		return "", err
	}
	if tag.RowsAffected() != 1 {
		return "", dailyError("分配总额超过同账户同币种可用资金，或币种精度已变化")
	}
	if err = reserveCapital(ctx, tx, b.Account, ccy, b.Allocation); err != nil {
		return "", err
	}
	var stream string
	err = tx.QueryRow(ctx, `INSERT INTO manager_portfolio(market,account_id,contract,product,currency,allocation,creator,reason)
 VALUES($1,$2,$3,$4,$5,$6::text::numeric,$7,$8) RETURNING stream`, b.Market, b.Account, b.Contract, product, ccy, minorDisplay(units, digits), user, reason).Scan(&stream)
	if err != nil {
		return "", err
	}
	// Never resolve a historical close through the current routing table.
	if route.Managed {
		tag, e := tx.Exec(ctx, `INSERT INTO manager_close_routes(stream,master,counter,vendor,broker,external)
 SELECT $1,$2,code,vendor,broker,external FROM manager_counter_accounts WHERE code=$3 AND enabled`, stream, route.Master, route.Counter)
		if e != nil {
			return "", e
		}
		if tag.RowsAffected() != 1 {
			return "", dailyError("柜台归属已变化")
		}
	}
	var clash bool
	if err = tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_ops_exchange WHERE code=$1)
 OR EXISTS(SELECT FROM manager_market_versions WHERE market=$1)`, stream).Scan(&clash); err != nil {
		return "", err
	}
	if clash {
		return "", dailyError("账簿编号与已有市场冲突")
	}
	return stream, audit(ctx, tx, user, "登记组合账簿", stream, reason, nil, gin.H{"binding": b, "product": product, "currency": ccy})
}
func streamOpening(ctx context.Context, tx pgx.Tx, key, venue string, b dailyBinding, ccy, available string) (string, error) {
	if key != venue {
		var amount string
		err := tx.QueryRow(ctx, `SELECT s.allocation::text FROM manager_portfolio s
  JOIN manager_portfolio_funds f USING(account_id,currency)
  JOIN manager_ops_currency u ON u.code=f.currency AND u.digits=f.digits
  JOIN manager_ops_contract c ON c.code=s.contract AND c.product=s.product
  WHERE s.stream=$1 AND s.market=$2 AND s.account_id=$3 AND s.contract=$4 AND s.currency=$5
    AND (EXISTS (SELECT FROM manager_daily_owners o WHERE o.market=s.stream)
     OR f.reserved<=nullif($6::text,'')::numeric)`, key, venue, b.Account, b.Contract, ccy, available).Scan(&amount)
		if errors.Is(err, pgx.ErrNoRows) {
			return "", dailyError("账户、合约、资金或币种与组合账簿分配不符")
		}
		return amount, err
	}
	var conflict bool
	err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_daily_owners WHERE
 (market=$1 AND (account_id<>$2 OR contract<>$3)) OR (market<>$1 AND account_id=$2))
 OR EXISTS(SELECT FROM manager_book_modes WHERE account_id=$2 AND portfolio)`, key, b.Account, b.Contract).Scan(&conflict)
	if conflict {
		return "", dailyError("市场或账户已绑定其他连续账簿，禁止重复使用本金或换绑")
	}
	return available, err
}
func pinStream(ctx context.Context, tx pgx.Tx, key string, b dailyBinding) error {
	venue, err := physicalMarket(ctx, tx, key)
	if err != nil {
		return err
	}
	// Recheck route restrictions only at first admission. An existing
	// continuous owner keeps its original recovery and settlement path.
	var existing bool
	if err := tx.QueryRow(ctx, "SELECT EXISTS(SELECT FROM manager_daily_owners WHERE market=$1)", key).Scan(&existing); err != nil {
		return err
	}
	if !existing {
		route, err := resolveMarket(ctx, tx, b.Account, venue)
		if err != nil {
			return err
		}
		if route.Managed && (route.CloseOnly || route.Denial != "") {
			return dailyError("新开账簿必须具备可开仓的主账户路由")
		}
	}
	// Portfolio admission was serialized at registration, before this cut.
	// An existing binding is immutable and can be used concurrently by its
	// independently scheduled owner without writing a shared account row.
	if key == venue {
		if err = claimBookMode(ctx, tx, b.Account, false); err != nil {
			return err
		}
	}
	_, err = tx.Exec(ctx, `INSERT INTO manager_daily_owners(market,account_id,contract,stream)
 VALUES($1,$2,$3,nullif($1,$4)) ON CONFLICT(market) DO NOTHING`, key, b.Account, b.Contract, venue)
	return err
}

// Reserve in the owning currency row, shared with transfer and reversal holds.
// No trading process reads this row. Rollback releases the entire registration.
func reserveCapital(ctx context.Context, tx pgx.Tx, account, currency, amount string) error {
	tag, err := tx.Exec(ctx, `UPDATE manager_fund_balances SET allocated=allocated+$3::text::numeric,
 version=version+1,updated_at=clock_timestamp() WHERE account_id=$1 AND currency=$2
 AND $3::text::numeric>0 AND available-allocated >= $3::text::numeric`, account, currency, amount)
	if err != nil {
		return err
	}
	if tag.RowsAffected() != 1 {
		return dailyError("账户可分配资金不足，请核对在途冻结和账簿占用")
	}
	return nil
}

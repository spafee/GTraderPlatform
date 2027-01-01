package main

import (
	"context"
	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"math/big"
	"slices"
)

type riskLine struct {
	Market    string `json:"market"`
	Version   string `json:"version"`
	Day       string `json:"day"`
	Threshold string `json:"threshold"`
	Reached   bool   `json:"reached"`
}

// Account equity is shared across markets. Only apply thresholds from
// remaining positions of this account in the verified currency ledger.
func (p fundPicture) marketLines(ctx context.Context, tx pgx.Tx, wanted map[string]gin.H) (map[string][]riskLine, error) {
	members := map[string]map[string]bool{}
	markets := []string{}
	for _, lot := range p.inventory {
		id := lot.key.account
		if lot.lots <= 0 || wanted[id] == nil {
			continue
		}
		if lot.market == "" {
			wanted[id]["riskLineWarning"] = "持仓缺少市场归属，预警线核对不完整"
			continue
		}
		if members[lot.market] == nil {
			members[lot.market] = map[string]bool{}
			markets = append(markets, lot.market)
		}
		members[lot.market][id] = true
	}
	if len(markets) == 0 {
		return nil, nil
	}
	rows, err := tx.Query(ctx, `SELECT DISTINCT ON (market) market,id::text,to_char(day,'YYYY-MM-DD'),trim_scale(amount)::text
 FROM manager_market_rules WHERE setting='riskAlert' AND market=ANY($1::text[]) AND day<=$2::date AND state='approved'
 ORDER BY market,day DESC,id DESC`, markets, tradeDay)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	result := map[string][]riskLine{}
	for rows.Next() {
		var line riskLine
		if err := rows.Scan(&line.Market, &line.Version, &line.Day, &line.Threshold); err != nil {
			return nil, err
		}
		// A reviewed rollback to zero disables this market only. It must not
		// fall through to an older nonzero version.
		if line.Threshold == "0" {
			continue
		}
		for id := range members[line.Market] {
			result[id] = append(result[id], line)
		}
	}
	return result, rows.Err()
}

func applyRiskLines(r gin.H, lines []riskLine, percent *big.Rat) {
	if len(lines) == 0 {
		return
	}
	checks := slices.Clone(lines)
	for i := range checks {
		checks[i].Reached = percent.Cmp(rateNumber(checks[i].Threshold)) >= 0
	}
	r["riskLines"] = checks
}

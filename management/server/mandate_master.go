package main

import (
	"context"
	"slices"

	"github.com/jackc/pgx/v5"
)

// Only instrument scope propagates. A master never grants a right missing
// on a child. Legacy accounts without a scope remain independently managed.
type masterScopeReceipt struct {
	Mode    string `json:"mode"`
	Grant   string `json:"grant"`
	Receipt string `json:"receipt"`
}

const masterScopeStarted = `EXISTS(SELECT FROM manager_mandates m WHERE m.account=a.id
 AND m.state='approved' AND m.starts<=$2::date AND m.policy->>'childScope' IN ('restrict','independent'))`

func checkScopeChange(ctx context.Context, tx pgx.Tx, p principal, account, day, mode, revokes string) error {
	var master, started bool
	if err := tx.QueryRow(ctx, `SELECT level='主账户' AND purpose='交易账户',`+masterScopeStarted+` FROM manager_accounts a WHERE a.id=$1`, account, day).Scan(&master, &started); err != nil {
		return err
	}
	// A revocation also cancels scheduled grants, even when its date
	// precedes the first effective parent restriction.
	if revokes != "" && !started && !p.AllAccounts {
		if err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM manager_mandates WHERE account=$1 AND state='approved' AND policy->>'childScope' IN ('restrict','independent'))`, account).Scan(&started); err != nil {
			return err
		}
	}
	if mode == "" && !started {
		return nil
	}
	if !p.AllAccounts {
		return errScope
	}
	if mode != "" && !master {
		return mandateError("子账户交易范围只能在交易主账户上设置")
	}
	if mode == "" && revokes == "" {
		return mandateError("请明确指定子账户沿用主账户交易范围或独立授权")
	}
	return nil
}

func (q mandateProbe) masterScope(ctx context.Context, tx pgx.Tx, master, market, product string) (*masterScopeReceipt, string, error) {
	if master == q.Account || master == "" {
		return nil, "", nil
	}
	var versions grantVersions
	var started bool
	if err := tx.QueryRow(ctx, `SELECT version,`+grantFloorSQL+`,`+masterScopeStarted+` FROM manager_accounts a WHERE a.id=$1`, master, q.Day).Scan(&versions.current, &versions.floor, &started); err != nil {
		return nil, "", err
	}
	if !started {
		return nil, "", nil
	}
	g, err := currentMandate(ctx, tx, master, q.Day)
	if err != nil {
		return nil, "", err
	}
	if !versions.accepts(g) {
		return nil, "主账户交易范围已失效或尚未核验接收回执", nil
	}
	proof := &masterScopeReceipt{g.Policy.ChildScope, g.ID, g.Receipt}
	switch proof.Mode {
	case "restrict":
		p := g.Policy
		if !slices.Contains(p.Markets, market) || !mandateHas(p.Products, product) || !mandateHas(p.Contracts, q.Contract) {
			return proof, "超出主账户允许的交易所、品种或合约范围", nil
		}
	case "independent":
	default:
		return nil, "请核对主账户对子账户的交易范围设置", nil
	}
	return proof, "", nil
}

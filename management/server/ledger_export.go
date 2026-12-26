package main

import (
	"bytes"
	"encoding/csv"
	"github.com/gin-gonic/gin"
	"time"
)

func (a accounts) sendLedger(c *gin.Context, q ledgerQuery, out ledgerResponse) {
	var file bytes.Buffer
	file.WriteString("\uFEFF")
	w := csv.NewWriter(&file)
	w.UseCRLF = true
	if err := w.Write([]string{"流水号", "申请号", "业务编号", "原申请号", "交易日", "记录时间(UTC)", "业务", "事件", "账户", "币种", "对方账户", "对方币种", "收付", "冻结变化", "费用变化", "变动前余额", "变动后余额", "变动前权益", "变动后权益", "变动前冻结", "变动后冻结", "变动前可用", "变动后可用", "经办人", "申请人", "原因"}); err != nil {
		internal(c, err)
		return
	}
	for _, r := range out.Items {
		reason := r.Reason
		if bulkCSVPrefix(reason) {
			reason = "'" + reason
		}
		if err := w.Write([]string{r.ID, r.Request, r.ClientID, r.Original, r.Day, r.At.UTC().Format(time.RFC3339Nano), ledgerKinds[r.Kind], ledgerEvents[r.Event], r.Account, r.Currency, r.Peer, r.PeerCurrency, r.Delta, r.HeldDelta, r.FeeDelta, r.BalanceBefore, r.BalanceAfter, r.EquityBefore, r.EquityAfter, r.HeldBefore, r.HeldAfter, r.AvailableBefore, r.AvailableAfter, r.Actor, r.Applicant, reason}); err != nil {
			internal(c, err)
			return
		}
	}
	w.Flush()
	if err := w.Error(); err != nil {
		internal(c, err)
		return
	}
	if err := record(c.Request.Context(), a.db, actor(c).Username, "导出资金流水", "资金流水", "", gin.H{"count": out.Total, "filter": q}); err != nil {
		internal(c, err)
		return
	}
	c.Header("Content-Disposition", "attachment; filename=fund-ledger.csv")
	c.Data(200, "text/csv; charset=utf-8", file.Bytes())
}

package main

import (
	"gtrader/manager/internal/marketwire"
)

type revisionCurrent struct {
	Adjustment  string         `json:"adjustment"`
	Day         string         `json:"day"`
	Version     string         `json:"version"`
	Mark        string         `json:"mark"`
	RateVersion string         `json:"rateVersion"`
	Revision    string         `json:"revision"`
	Account     string         `json:"account"`
	Contract    string         `json:"contract"`
	Currency    string         `json:"currency"`
	Group       string         `json:"group"`
	Statement   dailyStatement `json:"statement"`
	Published   bool           `json:"published"`
}
type revisionRow struct {
	Day    string          `json:"day"`
	Before revisionCurrent `json:"before"`
	After  revisionCurrent `json:"after"`
	Delta  dailyStatement  `json:"delta"`
}
type revisionSource struct {
	PriorRevised bool
	Card         dailyCard
	Bill         marketwire.Settlement
	Current      revisionCurrent
	Next         string
}
type revisionInput struct {
	Adjustment string `json:"adjustment"`
	Market     string `json:"market"`
	Day        string `json:"day"`
	Scope      string `json:"scope"`
	Target     string `json:"target"`
	Mark       string `json:"mark"`
	Rates      bool   `json:"rates"`
	Reason     string `json:"reason"`
}
type revisionJob struct {
	revisionInput
	ID         string        `json:"id"`
	State      string        `json:"state"`
	Proposer   string        `json:"proposer"`
	ReviewedAt string        `json:"reviewedAt,omitempty"`
	Reviewer   string        `json:"reviewer"`
	Operator   string        `json:"operator"`
	Mode       string        `json:"mode"`
	Due        string        `json:"due"`
	Detail     string        `json:"detail"`
	Through    string        `json:"through"`
	Prepared   bool          `json:"prepared"`
	Created    string        `json:"created"`
	Confirmed  string        `json:"confirmed"`
	Nonce      string        `json:"nonce"`
	LookupBy   string        `json:"lookupBy,omitempty"`
	ActiveDay  string        `json:"activeDay"`
	Fills      string        `json:"fills"`
	Available  string        `json:"available"`
	Revision   string        `json:"revision"`
	Rows       []revisionRow `json:"rows,omitempty"`
}

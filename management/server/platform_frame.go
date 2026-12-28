package main

// A frame describes one isolated, synthetic memory-platform segment. It has
// no authority to transmit orders, unlock accounts or finalize settlement.
type platformFrame struct {
	ID       string `json:"id"`
	Day      string `json:"day"`
	Account  string `json:"account"`
	Market   string `json:"market"`
	Product  string `json:"product"`
	Contract string `json:"contract"`
	Strategy string `json:"strategy"`
	Order    string `json:"order"`
	Fill     string `json:"fill"`
	Price    string `json:"price"`
	Side     string `json:"side"`
	At       string `json:"at"`
	Lots     int    `json:"lots"`
	Cutoff   int64  `json:"cutoff"`
}

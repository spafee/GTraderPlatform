package main

// Version 9 handoff limits. A desk can have fewer admissions than rows
// (batches), and rejected rows need no subsequent order reports.
const (
	deskEvents       = 12288
	deskRows         = 4096
	deskBooks        = 8
	bookInstructions = 256
	bookPartialFills = 256
	deskOrders       = deskBooks * bookInstructions
	deskPartials     = deskBooks * bookPartialFills
)

// A live order can still need a cancellation request and its terminal
// confirmation. A late full fill replaces, rather than adds to, that terminal.
func (d *traderDesk) pendingReports() int {
	n := 0
	for _, o := range d.orders {
		if o.decision.Working > 0 {
			n++
			if !o.pending {
				n++
			}
		}
	}
	return n
}

// Called only for new settlement events, under the desk lock. Leave room for
// every remaining admission, partial fill, cancel and final report. No scan
// is needed before the worst-case trading reserve can possibly be reached.
func (d *traderDesk) settlementRoom() bool {
	free := deskEvents - len(d.journal.Events)
	if free > deskRows+2*deskOrders+deskPartials {
		return true
	}
	rows := deskRows - d.recorded
	future := min(rows, deskOrders-len(d.orders))
	partials := deskPartials
	for _, b := range d.books {
		partials -= b.partials
	}
	return free > rows+2*future+partials+d.pendingReports()
}

// Older journals can already have consumed the trading reserve. Never let
// new work take slots needed to finish orders already on such a desk.
func (d *traderDesk) hasReportRoom(rows int) bool {
	if d.journal == nil {
		return true
	}
	free := deskEvents - len(d.journal.Events)
	return free > 2*deskOrders || free > d.pendingReports()+2*min(rows, deskOrders-len(d.orders))
}

func (d *traderDesk) reportRoom(o *bookOrder, action string, filled int) bool {
	if d.journal == nil || o.repeatReport(action, filled) {
		return true
	}
	if action == "fill" && filled < o.order.Lots {
		return d.hasReportRoom(0)
	}
	return len(d.journal.Events) < deskEvents
}

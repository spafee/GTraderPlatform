package main

import (
	"bufio"
	"bytes"
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/json"
	"fmt"
	"io"
	"maps"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// A desk belongs to exactly one offline API instance. No state is recovered
// by guessing, reissuing orders or silently replacing a failed owner.
type traderDesk struct {
	pendingRisk sync.Map
	markApply   sync.Mutex
	accounts
	epoch     string
	mu        sync.Mutex
	books     map[[2]string]*traderBook
	assigned  map[[2]string]string
	receipts  map[[2]string]*bookReceipt
	orders    []*bookOrder
	recorded  int
	published atomic.Pointer[deskPicture]
	latest    *orderChange
	journal   *deskJournal
	sealed    bool
}

type bookReceipt struct {
	digest [32]byte
	body   []byte
}
type bookTicket struct {
	key     [2]string
	digest  [32]byte
	prior   *bookReceipt
	book    *traderBook
	updates []allocationChange
	bind    func()
}

type traderBook struct {
	quotes         map[quoteKey]deskQuote
	closings       map[string]deskClosing
	marks          map[string]deskAdjustment
	market         marketHistory
	signals        []signalRecord
	opening        bookBases
	digits         int
	scopes         map[[2]string]bool
	master         string
	ids            map[string]int
	used, partials int
	ownerVersion   uint64
	lastImage      string
	retainProof    bool
	check          *familyCheck
	process        *os.Process
	exitErr        error
	writer         io.WriteCloser
	reader         *bufio.Reader
	output         *os.File
	latest         time.Time
	done           chan struct{}
	frozen         bool
}

type bookConflict string

func (e bookConflict) Error() string { return string(e) }

func newTraderDesk(a accounts) *traderDesk {
	return &traderDesk{accounts: a, epoch: rand.Text(), books: make(map[[2]string]*traderBook), assigned: make(map[[2]string]string), receipts: make(map[[2]string]*bookReceipt)}
}
func (d *traderDesk) ticket(orders []familyOrder, id string) bookTicket {
	raw, _ := json.Marshal(orders)
	key := [2]string{orders[0].Trader, id}
	return bookTicket{key: key, digest: sha256.Sum256(raw), prior: d.receipts[key]}
}

// Pin the complete family, including silent siblings. Equal aggregate cash
// after a transfer does not imply an unchanged distribution of available funds.
func (d *traderDesk) prepare(ctx context.Context, tx pgx.Tx, t *bookTicket, master, currency string, orders []familyOrder, rows []familyDecision) error {
	digits := -1
	for _, r := range rows {
		if r.Reason == "" {
			digits = r.Quote.Digits
			break
		}
	}
	members, err := readBookBases(ctx, tx, master, currency, digits)
	if err != nil {
		return err
	}
	if err = d.plan(t, master, currency, digits, members, orders, rows); err != nil {
		return err
	}
	t.updates, err = t.book.allocations(ctx, tx, currency, members)
	return err
}

func (d *traderDesk) plan(t *bookTicket, master, currency string, digits int, members bookBases, orders []familyOrder, rows []familyDecision) error {
	for id := range members {
		if prior := d.assigned[[2]string{id, currency}]; prior != "" && prior != master {
			return bookConflict("交易账户归属已变化，须核对原账簿")
		}
	}
	key := [2]string{master, currency}
	b := d.books[key]
	if b != nil && b.stopped() {
		return bookConflict("模拟核心已停止，保留原占用，须交接核对")
	}
	if b == nil {
		if len(d.books) >= deskBooks {
			return bookConflict("模拟账簿数量已达上限")
		}
		b = &traderBook{retainProof: d.journal != nil, master: master, opening: members, digits: digits, ids: make(map[string]int), scopes: make(map[[2]string]bool), check: newFamilyCheck()}
	}
	at, _ := time.Parse(time.RFC3339, orders[0].At)
	if at.Before(b.latest) {
		return bookConflict("模拟时刻不可早于上次准入")
	}
	if digits != b.digits {
		return bookConflict("币种精度变化")
	}
	points := maps.Clone(b.market)
	if points == nil {
		points = marketHistory{}
	}
	scopes := map[[2]string]bool{}
	n := 0
	for i, r := range rows {
		if r.Reason != "" {
			continue
		}
		if r.Quote.Digits != b.digits {
			return bookConflict("币种精度变化")
		}
		n++
		if !points.advance(orders[i]) {
			return bookConflict("该合约的模拟市价盘口已使用或时间倒退")
		}
		k := [2]string{r.Account, orders[i].Contract}
		for _, prior := range d.books {
			if prior != b && prior.scopes[k] {
				return bookConflict("合约已在其他模拟账簿核算，请核对原有持仓与数量占用")
			}
		}
		if q := orders[i]; q.Strategy != "" && q.Top == nil {
			for _, other := range d.books {
				for _, previous := range other.signals {
					if previous.conditional && previous.trader == q.Trader && previous.strategy == q.Strategy {
						return bookConflict("条件单策略编号不可改为直接委托")
					}
				}
			}
		}
		if !b.scopes[k] {
			scopes[k] = true
		}
	}
	for i, q := range orders {
		if q.Top != nil {
			if len(orders) != 1 || n != 1 {
				return errFamilyReceipt
			}
			for _, other := range d.books {
				if other == b {
					continue
				}
				for _, previous := range other.signals {
					if previous.trader == q.Trader && previous.strategy == q.Strategy && (previous.conditional || q.OrderType == "condition") {
						return bookConflict("条件单策略编号已绑定其他账簿")
					}
				}
			}
			if _, err := b.nextSignal(q, rows[i]); err != nil {
				return err
			}
		}
	}
	if b.used+n > bookInstructions || len(b.scopes)+len(scopes) > 32 {
		return bookConflict("模拟账簿容量不足，保留原冻结")
	}
	t.book = b
	// Publish the prepared bindings only after the read-only transaction ends.
	t.bind = func() {
		d.books[key] = b
		for id := range members {
			d.assigned[[2]string{id, currency}] = master
		}
		for k := range scopes {
			b.scopes[k] = true
		}
		b.market = points
		b.latest = at
		b.used += n
	}
	return nil
}

func (b *traderBook) start() error {
	bin := os.Getenv("MANAGER_MARKET_SOURCE")
	if !filepath.IsAbs(bin) {
		return errFamilyReceipt
	}
	cmd := exec.Command(bin, "--family-book-v11")
	cmd.Env = []string{"LC_ALL=C"}
	in, err := cmd.StdinPipe()
	if err != nil {
		return err
	}
	out, w, err := os.Pipe()
	if err != nil {
		in.Close()
		return err
	}
	cmd.Stdout = w
	err = cmd.Start()
	w.Close()
	if err != nil {
		in.Close()
		out.Close()
		return err
	}
	b.process = cmd.Process
	b.writer = in
	b.reader = bufio.NewReader(out)
	b.output = out
	b.done = make(chan struct{})
	go func() { b.exitErr = cmd.Wait(); close(b.done) }()
	return nil
}
func (b *traderBook) stopped() bool {
	select {
	case <-b.done:
		return true
	default:
		return false
	}
}

func (b *traderBook) freeze() {
	b.lastImage = ""
	b.frozen = true
	if b.process != nil {
		_ = b.process.Kill()
		_ = b.writer.Close()
		_ = b.output.Close()
	}
}

// Cancellation of the HTTP connection cannot turn a delivered command into
// an unreserved retry. Finish reconciliation or freeze the whole affected book.
func (b *traderBook) apply(orders []familyOrder, rows []familyDecision) error {
	if b.frozen {
		return errFamilyReceipt
	}
	if b.process == nil {
		if err := b.start(); err != nil {
			return err
		}
	}
	input, n := familyInput(b.ids, orders, rows)
	if orders[0].Top != nil {
		return b.applySignal(orders[0], &rows[0], input)
	}
	out, err := b.exchange(input, n)
	if err != nil {
		return err
	}
	if err := b.check.verify(orders, rows, &out.Buffer); err != nil {
		return err
	}
	return b.verifyCut(out.cut)
}

type ownerResponse struct {
	bytes.Buffer
	cut string
}

func (b *traderBook) expectedCut(version uint64) string {
	var gross, day int64
	for _, u := range b.check.usage {
		gross += u.Gross
		day += u.Day
	}
	return fmt.Sprintln("end", b.ids[b.master], b.used, version, b.check.sequence, b.check.family, b.check.working, gross, day)
}

// Verify a complete transition, including updates with no new orders.
// Only advance the version after all individual receipts also match.
func (b *traderBook) verifyCut(cut string) error {
	next := b.ownerVersion + 1
	if next == 0 || b.check.working < 0 || cut != b.expectedCut(next) {
		return errFamilyReceipt
	}
	b.ownerVersion = next
	return nil
}
func (b *traderBook) exchange(input string, n int) (*ownerResponse, error) {
	// Invalidate the previous proof before the first byte of a mutation.
	// A short write or incomplete reply can never fall back to an older cut.
	b.lastImage = ""
	return b.readOwner(input, n, b.retainProof)
}

func (b *traderBook) readOwner(input string, n int, retain bool) (*ownerResponse, error) {
	timer := time.AfterFunc(3*time.Second, func() { _ = b.process.Kill() })
	defer timer.Stop()
	if _, err := io.WriteString(b.writer, input); err != nil {
		return nil, err
	}
	var out ownerResponse
	for i := 0; i < n; i++ {
		line, err := b.reader.ReadSlice('\n')
		if err != nil {
			return nil, err
		}
		out.Write(line)
	}
	end, err := b.reader.ReadSlice('\n')
	if err != nil {
		return nil, errFamilyReceipt
	}
	out.cut = string(end)
	var proof strings.Builder
	if retain {
		// Cold protocol only. The C++ owner never waits for durable storage.
		if _, err := io.WriteString(b.writer, fmt.Sprintln(b.ids[b.master], -3)); err != nil {
			return nil, err
		}
		// Same bounded capacities as FamilyBook. No unbounded read on a bad reply.
		for i := 0; ; i++ {
			// FIFO storage admits at most four parcels per command.
			if i > 512+32+256+256+4*256+32 {
				return nil, errFamilyReceipt
			}
			line, err := b.reader.ReadSlice('\n')
			if err != nil || len(line) > 1024 {
				return nil, errFamilyReceipt
			}
			proof.Write(line)
			if bytes.HasPrefix(line, []byte("end ")) {
				if string(line) != out.cut {
					return nil, errFamilyReceipt
				}
				break
			}
		}
	}
	if !timer.Stop() {
		return nil, errFamilyReceipt
	}
	if retain {
		b.lastImage = proof.String()
	}
	return &out, nil
}

func (d *traderDesk) submit(c *gin.Context, t bookTicket, orders []familyOrder, rows []familyDecision) {
	if t.prior != nil {
		if t.prior.body == nil {
			fail(c, 503, "该编号结果未决，请勿重发")
			return
		}
		c.Data(200, "application/json; charset=utf-8", t.prior.body)
		return
	}
	if d.recorded+len(rows) > deskRows || !d.hasReportRoom(len(rows)) {
		fail(c, 409, "模拟回执容量不足，原回执继续保留")
		return
	}
	defer d.publishFunds()
	var event deskEvent
	if d.journal != nil {
		event = captureAdmission(t, orders, rows)
	}
	body, err := d.execute(t, orders, rows)
	if err != nil {
		fail(c, 503, "模拟账簿已冻结，结果未决，请勿重发")
		return
	}
	if d.journal != nil {
		event.Expected = body
		d.journal.Events = append(d.journal.Events, event)
	}
	c.Data(200, "application/json; charset=utf-8", body)
}

func (d *traderDesk) execute(t bookTicket, orders []familyOrder, rows []familyDecision) ([]byte, error) {
	// Record the request before writing to the owner. An incomplete outcome
	// remains unresolved even if a later permission check would reject it.
	record := &bookReceipt{digest: t.digest}
	d.receipts[t.key] = record
	d.recorded += len(rows)
	if t.book != nil {
		if err := t.book.reallocate(t.updates); err != nil {
			t.book.freeze()
			return nil, err
		}
		t.bind()
		if err := t.book.apply(orders, rows); err != nil {
			t.book.freeze()
			return nil, err
		}
	}
	body, err := json.Marshal(gin.H{"offline": true, "orders": rows, "book": d.epoch, "request": t.key[1]})
	if err != nil {
		if t.book != nil {
			t.book.freeze()
		}
		return nil, err
	}
	for i, r := range rows {
		// Only a single compiled quote reaches applySignal. A local policy
		// denial has no book and must not appear as an evaluated quote.
		if t.book != nil && orders[i].Top != nil {
			d.captureSignal(t.key[1], orders[i], r)
		}
		if t.book != nil && (r.Token != "" || r.observed) {
			t.book.rememberQuote(orders[i], r, false)
		}
		if r.observed {
			continue
		} // No order or rejection when the threshold was not met.
		o := &bookOrder{book: t.book, request: t.key[1], row: i + 1, order: orders[i], decision: r}
		d.captureOrder(o)
		if r.Token != "" {
			d.orders = append(d.orders, o)
		}
	}
	d.recordRisk(t, rows)
	record.body = body
	return body, nil
}

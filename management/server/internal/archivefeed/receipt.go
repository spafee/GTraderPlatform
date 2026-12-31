package archivefeed

import (
	"bufio"
	"cmp"
	"encoding/binary"
	"fmt"
	"hash/crc32"
	"io"
	"maps"
	"os"
	"path/filepath"
	"slices"
	"strconv"
)

// Settlement is a read-only comparison of one completed batch. Money is in
// currency minor units. Opaque IDs and signed quantities stay exact in JSON.
type Settlement struct {
	Day        string               `json:"day"`
	Rows       int64                `json:"rows"`
	Orders     int64                `json:"orders"`
	Fills      int64                `json:"fills"`
	Consumer   string               `json:"consumer"`
	Generation string               `json:"generation"`
	Accounts   []SettlementAccount  `json:"accounts"`
	Positions  []SettlementPosition `json:"positions"`
}
type SettlementAccount struct {
	Account   string `json:"account"`
	Currency  string `json:"currency"`
	Decimals  int    `json:"decimals"`
	Opening   string `json:"opening"`
	Balance   string `json:"balance"`
	Available string `json:"available"`
	Margin    string `json:"margin"`
	Fee       string `json:"fee"`
	Turnover  string `json:"turnover"`
	Lots      string `json:"lots"`
}
type SettlementPosition struct {
	Account    string `json:"account"`
	Venue      string `json:"venue"`
	Instrument string `json:"instrument"`
	Lots       string `json:"lots"`
}

func decimal(n uint64) string { return strconv.FormatUint(n, 10) }

// Verify accepts the Linux little-endian TestConsumer v2 format only. The
// collector must publish committed only after the producer confirms resolve.
// Its payload contains no independent indication of process exit or authority.
func Verify(dir string) (*Settlement, error) {
	s, err := Open(dir)
	if err != nil {
		return nil, err
	}
	st := s.last
	// Each order occupies 18 order, 23 line, 46 ingress and 8 amount words.
	// Bound all retained work by the producer's 256 MiB receipt budget and
	// allow up to one MiB of configuration rows before business events.
	const receiptBudget = 256 << 20
	const bytesPerOrder = 8 * (18 + 23 + 46 + 8)
	if st.Orders > receiptBudget/bytesPerOrder || st.Rows-3*st.Orders > (1<<20)/Size {
		return nil, ErrInvalid
	}
	if st.State != "ended" || st.Orders < 1 || st.Fills != st.Orders || s.file.Size() != st.Rows*Size {
		return nil, ErrInvalid
	}
	observed, err := regular(filepath.Join(dir, "observed"))
	if err != nil {
		return nil, err
	}
	defer observed.Close()
	committed, err := regular(filepath.Join(dir, "committed"))
	if err != nil {
		return nil, err
	}
	defer committed.Close()
	pin, err := committed.Stat()
	if err != nil || pin.Size() < st.Orders*bytesPerOrder || pin.Size() > receiptBudget || pin.Size()%8 != 0 {
		return nil, ErrInvalid
	}
	stable := func(f *os.File, prior os.FileInfo) bool {
		info, e := os.Lstat(f.Name())
		current, e2 := f.Stat()
		return e == nil && e2 == nil && os.SameFile(info, prior) && os.SameFile(current, prior) && current.Size() == prior.Size() && current.ModTime().Equal(prior.ModTime())
	}
	if !stable(observed, s.file) {
		return nil, ErrInvalid
	}
	sum := crc32.NewIEEE()
	batch, err := readBatch(bufio.NewReaderSize(io.TeeReader(observed, sum), 256<<10), st)
	if err != nil {
		return nil, err
	}
	result, err := batch.compare(bufio.NewReaderSize(committed, 256<<10), st, sum.Sum32())
	if err != nil {
		return nil, err
	}
	if _, err = s.Read(0); err != nil || s.last != st || !stable(observed, s.file) || !stable(committed, pin) {
		return nil, ErrInvalid
	}
	return result, nil
}

// Receipt sections follow encode_receipt in memory_settlement_delivery_v1.cpp.
// Never use untrusted receipt counts as allocation sizes or loop bounds.
type receiptReader struct {
	*bufio.Reader
	word uint64
	err  error
}

func (r *receiptReader) take() uint64 {
	if r.err != nil {
		return 0
	}
	b, err := r.Peek(8)
	if err != nil {
		r.err = ErrInvalid
		return 0
	}
	v := binary.LittleEndian.Uint64(b)
	r.Discard(8)
	r.word++
	return v
}

func (r *receiptReader) match(want ...uint64) {
	for _, w := range want {
		if r.take() != w && r.err == nil {
			r.err = fmt.Errorf("%w: receipt word %d", ErrInvalid, r.word)
		}
		if r.err != nil {
			return
		}
	}
}

func (b *receiptBatch) compare(in *bufio.Reader, st Status, crc uint32) (*Settlement, error) {
	r := receiptReader{Reader: in}
	n, rows := uint64(st.Orders), uint64(st.Rows)
	generation := st.Identity[2] + (n-1)/b.window
	consumer := uint64(18)
	r.match(2, consumer)
	r.match(st.Identity[:4]...)
	r.match(rows)
	r.match(st.Identity[4:]...)
	r.match(rows*Size, uint64(crc), 2, generation, b.day, 2*n, uint64(len(b.accounts)))
	result := &Settlement{
		Day: decimal(b.day), Rows: st.Rows, Orders: st.Orders, Fills: st.Fills,
		Consumer: decimal(consumer), Generation: decimal(generation),
		Accounts:  make([]SettlementAccount, 0, len(b.accounts)),
		Positions: make([]SettlementPosition, 0, len(b.positions)),
	}
	// Opening cash and rates are downstream funding terms, absent from GOA1.
	// Cross-check against the independent multi-capacity funding policy.
	for _, id := range slices.Sorted(maps.Keys(b.accounts)) {
		a := b.accounts[id]
		r.match(id, 1, 1, 2, 3, 'U', 'S', 'D')
		opening, marginLot, feeLot := r.take(), r.take(), r.take()
		if r.err != nil || opening != 100000000 || marginLot != 100 || feeLot != 2 {
			return nil, ErrInvalid
		}
		margin, fee := a.lots*marginLot, a.lots*feeLot
		balance := opening - fee
		available := balance - margin
		r.match(a.limit, rows, a.lots, 0, balance, available, margin, 0, fee, 0)
		result.Accounts = append(result.Accounts, SettlementAccount{
			Account: decimal(id), Currency: "USD", Decimals: 2,
			Opening: decimal(opening), Balance: decimal(balance), Available: decimal(available),
			Margin: decimal(margin), Fee: decimal(fee), Turnover: decimal(a.turnover), Lots: decimal(a.lots),
		})
	}
	r.match(uint64(len(b.positions)))
	for _, k := range slices.SortedFunc(maps.Keys(b.positions), func(a, c [3]uint64) int { return slices.Compare(a[:], c[:]) }) {
		lots := b.positions[k]
		r.match(k[0], k[1], k[2], uint64(lots))
		result.Positions = append(result.Positions, SettlementPosition{decimal(k[0]), decimal(k[1]), decimal(k[2]), strconv.FormatInt(lots, 10)})
	}
	// Orders and amounts use order ID order. Execution lines preserve archive
	// order. Ingress preserves the submit/fill sequence within each scope.
	orders := make([]int, len(b.fills))
	for i := range orders {
		orders[i] = i
	}
	slices.SortFunc(orders, func(i, j int) int { return cmp.Compare(b.fills[i].fact[6], b.fills[j].fact[6]) })
	r.match(n)
	for _, i := range orders {
		f := b.fills[i].fact
		r.match(f[5], f[9], f[10], f[6], f[8], f[3], 0, 1, 0, f[22], 0, uint64(positionSign(f[13])), 1, 0, 0, 0, 0, 0)
	}
	slices.SortFunc(b.routes, func(a, c *receiptRoute) int { return slices.Compare(a.scope[:], c.scope[:]) })
	r.match(uint64(len(b.routes)))
	for _, route := range b.routes {
		r.match(route.scope[:]...)
		r.match(st.Identity[2], route.count, route.feed)
		clock := r.take()
		if clock < route.sent || clock > route.report || clock-route.feed > route.cfg[34] {
			return nil, ErrInvalid
		}
		r.match(route.count, 2*route.count, uint64(route.position), 0, 0)
	}
	r.match(n)
	for _, fill := range b.fills {
		f, s := fill.fact, fill.route.scope
		r.match(f[18], f[4], s[6], s[5], f[17], f[2], f[2], 1, f[19], f[6], f[7], f[5], f[15], f[9], f[10], f[13], 1, f[22], s[7], 1, 1, f[22], 0)
	}
	r.match(uint64(len(b.routes)))
	for _, route := range b.routes {
		r.match(2 * route.count)
		for _, index := range route.indices {
			f := b.fills[index].fact
			submit := f
			submit[1], submit[17], submit[18], submit[19], submit[22] = 1, 0, f[2], 0, 0
			r.match(submit[:]...)
			r.match(f[:]...)
		}
	}
	r.match(n)
	for _, i := range orders {
		f := b.fills[i].fact
		r.match(f[6], f[5], 1, f[22]*100, 2, 100, 0, 0)
	}
	if r.err != nil {
		return nil, r.err
	}
	if _, err := in.ReadByte(); err != io.EOF {
		return nil, ErrInvalid
	}
	return result, nil
}

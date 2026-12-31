package archivefeed

import (
	"bytes"
	"encoding/binary"
	"hash/crc32"
	"os"
	"path/filepath"
	"testing"
)

func TestVerifyProducerReceipt(t *testing.T) {
	d := os.Getenv("GTRADER_ARCHIVE_TEST_DIR")
	if d == "" {
		t.Skip("requires a captured, confirmed multi-capacity cut")
	}
	result, err := Verify(d)
	if err != nil {
		t.Fatal(err)
	}
	if result.Orders != 200000 || result.Fills != 200000 || len(result.Accounts) != 4 || len(result.Positions) != 16 || result.Accounts[0].Turnover != "495000000" {
		t.Fatal(result)
	}
}

// A single fully filled order. Build the wire bytes independently of the
// reader. This deliberately has a different size from the full Linux run.
func receiptVector(t *testing.T) (string, []byte) {
	t.Helper()
	d := dir(t)
	scope := []uint64{1, 10, 7, 99, 31, 90, 7, 42, 20241128, 300, 20, 3, 7}
	config := []uint64{1, 99, 7, 11, 95, 12, 32, 5, 7, 99, 99, 11, 5, 0, 1}
	config = append(config, scope...)
	config = append(config, 902, 1, 802, 86, 8, 91, 43, 1, 1, 20, 3, 7, 10, 300, 7, 99, 1, 100, 1, 99, 2, 5000000000, 1, 1, 2, 2, 1, 1, 10, 300, 1, 7, 99, 1, 1, 2, 1, 2, 1, 0, 100, 0, 3, 'U', 'S', 'D', 3, 'U', 'T', 'C', 0, 0x4d424732, 1, 2, 0x4d424733, 2, 2)
	var rows [4][96]uint64
	rows[0][0] = uint64(len(config))
	copy(rows[0][2:], config)
	copy(rows[1][:], []uint64{1, 0, 10, 0, 0, 1, 20, 3, 7, 1, 7, 99, 9, 9, 2, 1, 20241128, 98, 99, 2, 4, 10})
	rows[1][48], rows[1][51], rows[1][94] = 3, 1, 7
	submit := []uint64{0, 1, 86, 100, 1, 10, 902, 1, 802, 7, 99, 1, 802, 1, 100, 31, 1, 0, 86, 0, 0, 1, 0}
	fill := []uint64{0, 3, 86, 100, 1, 10, 902, 1, 802, 7, 99, 1, 802, 1, 100, 31, 1, 2, 700000, 900000, 0, 1, 99}
	rows[2][0], rows[2][2], rows[2][48], rows[2][51], rows[2][55] = 3, 11, 5, 1, 1
	copy(rows[2][60:], submit)
	rows[3][0], rows[3][2] = 5, 13
	copy(rows[3][5:], fill)
	copy(rows[3][48:], []uint64{7, 0, 1, 0, 99, 0, 1, 1})
	var frames []byte
	for i, p := range rows {
		frame := vector(uint64(i + 1))
		if i > 0 {
			be.PutUint64(frame[154:], p[0])
			be.PutUint64(frame[178:], p[2])
			be.PutUint64(frame[186:], p[2])
		}
		for j, w := range p {
			be.PutUint64(frame[194+8*j:], w)
		}
		be.PutUint32(frame[Size-8:], crc32.ChecksumIEEE(frame[:Size-8]))
		frames = append(frames, frame...)
	}
	if err := Record(d, bytes.NewReader(packet(frames))); err != nil {
		t.Fatal(err)
	}
	words := []uint64{
		2, 18, 1, 99, 7, 11, 4, 0x4d424731, 1, 1, 11, 7, 11, 0, 0, 4 * Size, uint64(crc32.ChecksumIEEE(frames)), 2, 7, 20241128, 2, 1,
		10, 1, 1, 2, 3, 'U', 'S', 'D', 100000000, 100, 2, 8, 4, 1, 0, 99999998, 99999898, 100, 0, 2, 0,
		1, 10, 7, 99, 1,
		1, 10, 7, 99, 902, 802, 100, 0, 1, 0, 99, 0, 1, 1, 0, 0, 0, 0, 0, 1,
	}
	words = append(words, scope...)
	words = append(words, 7, 1, 9, 12, 1, 2, 1, 0, 0,
		1, 700000, 1, 7, 90, 2, 86, 86, 1, 900000, 902, 1, 10, 31, 7, 99, 1, 1, 99, 42, 1, 1, 99, 0, 1, 2)
	words = append(words, submit...)
	words = append(words, fill...)
	words = append(words, 1, 902, 10, 1, 9900, 2, 100, 0, 0)
	var file bytes.Buffer
	if err := binary.Write(&file, binary.LittleEndian, words); err != nil {
		t.Fatal(err)
	}
	return d, file.Bytes()
}

func TestVerifyReceipt(t *testing.T) {
	d, raw := receiptVector(t)
	write := func(data []byte) {
		t.Helper()
		if err := os.WriteFile(filepath.Join(d, "committed"), data, 0600); err != nil {
			t.Fatal(err)
		}
	}
	reject := func(label string, word int) {
		t.Helper()
		if got, err := Verify(d); err == nil || got != nil {
			t.Fatalf("accepted %s at %d", label, word)
		}
	}
	reject("unconfirmed", -1)
	write(raw)
	got, err := Verify(d)
	if err != nil {
		t.Fatal(err)
	}
	if got.Day != "20241128" || len(got.Accounts) != 1 || len(got.Positions) != 1 || got.Positions[0].Lots != "1" || got.Accounts[0].Available != "99999898" || got.Accounts[0].Turnover != "9900" {
		t.Fatal(got)
	}
	for i := 0; i < len(raw); i += 8 {
		raw[i+7] ^= 128
		write(raw)
		reject("changed receipt", i/8)
		raw[i+7] ^= 128
	}
	write(raw[:len(raw)-8])
	reject("short receipt", -1)
	write(append(raw, make([]byte, 8)...))
	reject("trailing receipt", -1)
	write(raw)
	s, err := Open(d)
	if err != nil {
		t.Fatal(err)
	}
	st := s.last
	st.State = "observing"
	if err := publish(d, st); err != nil {
		t.Fatal(err)
	}
	reject("unfinished", -1)
	if err := publish(d, s.last); err != nil {
		t.Fatal(err)
	}
	if err := os.Truncate(filepath.Join(d, "observed"), 4*Size-1); err != nil {
		t.Fatal(err)
	}
	reject("short observation", -1)
}

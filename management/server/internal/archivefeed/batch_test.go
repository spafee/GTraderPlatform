package archivefeed

import (
	"bytes"
	"os"
	"path/filepath"
	"testing"
)

func TestSealedBatchSwitch(t *testing.T) {
	root := filepath.Dir(dir(t))
	d, raw := receiptVector(t)
	frames, err := os.ReadFile(filepath.Join(d, "observed"))
	if err != nil {
		t.Fatal(err)
	}
	const key = "001782911261-00000000001577425469-0004167988"
	const next = "001782911261-00000000001577425470-0004167989"
	wire := append([]byte(key), packet(frames)...)
	wire = be.AppendUint64(wire, uint64(len(raw)))
	wire = be.AppendUint64(wire, 1)
	wire = be.AppendUint64(wire, 4)
	wire = append(wire, raw...)
	if err := Receive(root, bytes.NewReader(wire), 1<<20); err != nil {
		t.Fatal(err)
	}
	b, e := Current(root)
	if e != nil || b.State != "verified" || CheckEvidence(root, b) != nil {
		t.Fatal(b, e)
	}
	b.Settlement.Accounts[0].Balance = "0"
	if CheckEvidence(root, b) == nil {
		t.Fatal("modified result accepted")
	}
	if Receive(root, bytes.NewReader(wire), 1<<20) == nil {
		t.Fatal("replay accepted")
	}
	copy(wire, next)
	if Receive(root, bytes.NewReader(wire[:len(wire)-1]), 1<<20) == nil {
		t.Fatal("accepted truncation")
	}
	b, e = Current(root)
	if e != nil || b.State != "frozen" || b.Run != next || b.Settlement != nil {
		t.Fatal(b, e)
	}
	if _, e = os.Stat(filepath.Join(root, key, "result.json")); e != nil {
		t.Fatal(e)
	}
}

package traderlogin

import (
	"crypto/ed25519"
	"crypto/rand"
	"testing"
	"time"
)

func TestTraderProof(t *testing.T) {
	pub, key, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	p := Sign("T01", "02:00:00:00:00:01", key)
	now := time.Unix(p.Issued, 0)
	if !p.Valid(pub, now) || p.Valid(pub, now.Add(61*time.Second)) || p.Valid(pub, now.Add(-6*time.Second)) {
		t.Fatal("invalid lifetime")
	}
	p.Trader = "T02"
	if p.Valid(pub, now) {
		t.Fatal("substituted identity")
	}
}

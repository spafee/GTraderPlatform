// Package traderlogin defines the offline desktop login envelope. The signing
// key stays on the client. Neither a manager cookie nor a MAC is a credential.
package traderlogin

import (
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/json"
	"time"
)

type Claims struct {
	Trader    string `json:"trader"`
	MAC       string `json:"mac"`
	PublicKey string `json:"publicKey"`
	Nonce     string `json:"nonce"`
	Issued    int64  `json:"issued"`
}
type Proof struct {
	Claims
	Signature []byte `json:"signature"`
}

func (c Claims) message() []byte {
	b, _ := json.Marshal(c)
	return append([]byte("GTrader/offline/trader-login/v1\n"), b...)
}
func Sign(trader, mac string, key ed25519.PrivateKey) Proof {
	c := Claims{trader, mac, base64.StdEncoding.EncodeToString(key.Public().(ed25519.PublicKey)), rand.Text(), time.Now().Unix()}
	return Proof{c, ed25519.Sign(key, c.message())}
}
func (p Proof) Valid(key ed25519.PublicKey, now time.Time) bool {
	return len(key) == ed25519.PublicKeySize && len(p.Nonce) >= 22 && len(p.Nonce) <= 64 && p.Issued >= now.Unix()-60 && p.Issued <= now.Unix()+5 && ed25519.Verify(key, p.message(), p.Signature)
}

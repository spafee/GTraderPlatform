package main

import (
	"math/big"
	"testing"
)

func TestMoneyTextRules(t *testing.T) {
	for _, v := range []struct {
		amount     string
		digits     int
		rule, want string
	}{
		{"-2.445", 2, "half_even", "-2.44"}, {"2.455", 2, "half_even", "2.46"}, {"-0.005", 2, "half_up", "-0.01"},
		{"-0.00499", 2, "half_up", "0.00"}, {"2.99", 0, "truncate", "2"}, {"-2.5", 0, "half_even", "-2"}, {"3/7", 8, "half_up", "0.42857143"},
		{"1234567890123456789012.9999", 2, "half_up", "1234567890123456789013.00"},
		{"0", 2, "", ""}, {"1", 9, "truncate", ""}, {"3", -1, "half_up", ""},
	} {
		value, _ := new(big.Rat).SetString(v.amount)
		original := value.String()
		result, err := moneyText(value, v.digits, v.rule)
		if result != v.want || (err == nil) != (v.want != "") || original != value.String() {
			t.Fatalf("%+v -> %s %v", v, result, err)
		}
	}
}

package main

import (
	"bytes"
	"net"
	"path/filepath"
	"testing"
)

func TestTraderEnrollment(t *testing.T) {
	path := filepath.Join(t.TempDir(), "id")
	if _, err := identity(path, false); err == nil {
		t.Fatal("login issued a new identity")
	}
	key, err := identity(path, true)
	if err != nil {
		t.Fatal(err)
	}
	for _, enroll := range []bool{true, false} {
		same, err := identity(path, enroll)
		if err != nil || !bytes.Equal(key, same) {
			t.Fatal("identity changed")
		}
	}
	loop := &net.TCPAddr{IP: net.ParseIP("127.0.0.1")}
	for _, name := range []string{"", "02:22:33:44:55:66", "no-such-device-648"} {
		if interfaceMAC(loop, name) != "" {
			t.Fatal("unexpected MAC")
		}
	}
}

func TestTraderDefault(t *testing.T) {
	b := []byte(`{"orders":[{"account":"@default","lots":2},{"account":"0009"},{"account":""}]}`)
	ids := []string{"0001", "0009"}
	for _, id := range []string{"", "0002"} {
		if _, err := resolvePreferred(b, id, ids); err == nil {
			t.Fatal("no usable default")
		}
	}
	out, err := resolvePreferred(b, "0001", ids)
	if err != nil || string(out) != `{"orders":[{"account":"0001","lots":2},{"account":"0009"},{"account":""}]}` {
		t.Fatal(string(out), err)
	}
}

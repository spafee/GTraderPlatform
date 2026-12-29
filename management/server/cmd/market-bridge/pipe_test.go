package main

import (
	"io"
	"testing"
	"testing/synctest"
	"time"
)

func TestRepliesKeepOwnerOrder(t *testing.T) {
	for _, delay := range []time.Duration{0, time.Second} {
		t.Run(delay.String(), func(t *testing.T) { checkOwnerOrder(t, delay) })
	}
}

func checkOwnerOrder(t *testing.T, delay time.Duration) {
	synctest.Test(t, func(t *testing.T) {
		const roll = "roll DCE 20261225 1"
		const settle = "settle DCE 20261225 1"
		first, second := make(chan pipeReply, 1), make(chan pipeReply, 1)
		out, owner := io.Pipe()
		_, input := io.Pipe()
		p := process{input: input, pending: map[string]chan pipeReply{roll: first, settle: second}}
		go p.receive(out)
		emit := func(key string) string {
			t.Helper()
			line := "ok " + key + " 20261228 100 5 applied"
			if _, err := io.WriteString(owner, line+"\n"); err != nil {
				t.Fatal(err)
			}
			synctest.Wait()
			return line
		}
		earlier := emit(roll)
		time.Sleep(delay) // virtual time
		later := emit(settle)
		owner.Close()
		// Let the settlement consumer read its reply first.
		b, a := <-second, <-first
		if a.line != earlier || b.line != later || b.at.Sub(a.at) != max(delay, time.Nanosecond) {
			t.Fatal("receipt order depended on the reader", a, b)
		}
	})
}

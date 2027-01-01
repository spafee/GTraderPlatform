// desk-router sits behind an existing TLS gateway. It owns no business
// state or credentials and listens exclusively on IPv4 loopback.
package main

import (
	"context"
	"errors"
	"flag"
	"log"
	"net/http"
	"os"
	"os/signal"
	"syscall"
	"time"

	"gtrader/manager/internal/deskrouter"
)

func main() {
	listen := flag.Int("listen", 0, "loopback port for the TLS gateway")
	api := flag.Int("api", 0, "management loopback port")
	trader := flag.Int("trader", 0, "offline trader loopback port")
	flag.Parse()
	if flag.NArg() != 0 || *listen == *api || *listen == *trader {
		log.Fatal("supply three distinct loopback ports")
	}
	addr, err := deskrouter.Address(*listen)
	if err != nil {
		log.Fatal(err)
	}
	h, err := deskrouter.New(*api, *trader)
	if err != nil {
		log.Fatal(err)
	}
	srv := &http.Server{Addr: addr, Handler: h, ReadHeaderTimeout: 5 * time.Second, IdleTimeout: 60 * time.Second}
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	done := make(chan error, 1)
	go func() {
		<-ctx.Done()
		drain, cancel := context.WithTimeout(context.Background(), 2*time.Minute)
		defer cancel()
		done <- srv.Shutdown(drain)
	}()
	if err := srv.ListenAndServe(); !errors.Is(err, http.ErrServerClosed) {
		log.Fatal(err)
	}
	if err := <-done; err != nil {
		log.Fatal(err)
	}
}

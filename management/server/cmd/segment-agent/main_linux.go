//go:build linux

// Command segment-agent never starts, signals or writes to a trading process.
// Each authenticated connection is for one batch and one configured source.
package main

import (
	"crypto/tls"
	"crypto/x509"
	"flag"
	"io"
	"log"
	"net"
	"os"
	"path/filepath"
	"time"

	"gtrader/manager/internal/archivefeed"
)

func main() {
	root := flag.String("root", "", "private publication directory for one host")
	ownerPath := flag.String("owner", "", "absolute path of allowed business owner")
	digest := flag.String("sha256", "", "approved owner binary digest")
	listen := flag.String("listen", "", "TLS receiver address")
	push := flag.String("push", "", "TLS destination")
	cert := flag.String("cert", "", "local TLS certificate")
	key := flag.String("key", "", "local TLS key")
	trust := flag.String("trust", "", "single peer's trusted certificate")
	serverName := flag.String("server-name", "", "expected receiver DNS name")
	budget := flag.Int64("budget", 1<<30, "maximum framed input bytes per batch")
	flag.Parse()
	if flag.NArg() != 0 || *budget <= 0 || (*listen != "" && *push != "") || (*push != "" && *root != "") || (*listen != "" && *ownerPath != "") {
		log.Fatal("invalid agent configuration")
	}
	if *push == "" {
		dir, err := filepath.EvalSymlinks(*root)
		if err != nil || dir != *root || !filepath.IsAbs(dir) {
			log.Fatal("private destination required")
		}
		st, err := os.Stat(dir)
		if err != nil || !st.IsDir() || st.Mode().Perm()&0077 != 0 {
			log.Fatal("destination must be private")
		}
	}
	var cfg *tls.Config
	if *listen != "" || *push != "" {
		pair, err := tls.LoadX509KeyPair(*cert, *key)
		if err != nil {
			log.Fatal(err)
		}
		trusted, err := os.ReadFile(*trust)
		if err != nil {
			log.Fatal(err)
		}
		pool := x509.NewCertPool()
		if !pool.AppendCertsFromPEM(trusted) {
			log.Fatal("invalid peer certificate")
		}
		cfg = &tls.Config{Certificates: []tls.Certificate{pair}, MinVersion: tls.VersionTLS13}
		if *listen != "" {
			cfg.ClientAuth = tls.RequireAndVerifyClientCert
			cfg.ClientCAs = pool
			log.Fatal(serve(*listen, cfg, *root, *budget))
		}
		if *serverName == "" {
			log.Fatal("receiver name required")
		}
		cfg.RootCAs = pool
		cfg.ServerName = *serverName
	}
	if !filepath.IsAbs(*ownerPath) {
		log.Fatal("owner path required")
	}
	err := watch(*ownerPath, *digest, func(o *owner) error {
		if *push == "" {
			r, w := io.Pipe()
			defer r.Close()
			sent := make(chan error, 1)
			go func() { e := o.send(w); w.CloseWithError(e); sent <- e }()
			err := archivefeed.Receive(*root, r, *budget)
			r.CloseWithError(err)
			if e := <-sent; e != nil {
				return e
			}
			return err
		}
		// Retry the handshake only. Never replay a partially transmitted cut.
		var conn *tls.Conn
		var err error
		for {
			conn, err = tls.DialWithDialer(&net.Dialer{Timeout: 5 * time.Second}, "tcp", *push, cfg)
			if err == nil || !o.alive() {
				break
			}
			time.Sleep(2 * time.Second)
		}
		if err != nil {
			return err
		}
		defer conn.Close()
		if err = conn.SetDeadline(time.Now().Add(48 * time.Hour)); err != nil {
			return err
		}
		if err = o.send(conn); err != nil {
			return err
		}
		if err = conn.CloseWrite(); err != nil {
			return err
		}
		var ack [1]byte
		if _, err = io.ReadFull(conn, ack[:]); err != nil || ack[0] != 1 {
			return archivefeed.ErrInvalid
		}
		return nil
	})
	if err != nil {
		log.Fatal(err)
	}
}

func serve(address string, cfg *tls.Config, root string, budget int64) error {
	listener, err := tls.Listen("tcp", address, cfg)
	if err != nil {
		return err
	}
	defer listener.Close()
	slots := make(chan struct{}, 4)
	for {
		conn, err := listener.Accept()
		if err != nil {
			return err
		}
		select {
		case slots <- struct{}{}:
		default:
			conn.Close()
			continue
		}
		go func() {
			defer func() { conn.Close(); <-slots }()
			if conn.SetDeadline(time.Now().Add(10*time.Second)) != nil || conn.(*tls.Conn).Handshake() != nil {
				return
			}
			if conn.SetDeadline(time.Now().Add(48*time.Hour)) != nil {
				return
			}
			if err := archivefeed.Receive(root, conn, budget); err != nil {
				log.Printf("unverified batch: %v", err)
				return
			}
			_, _ = conn.Write([]byte{1})
		}()
	}
}

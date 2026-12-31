//go:build linux

// Command segment-agent never starts, signals or writes to a trading process.
// Each authenticated connection is for one batch and one configured source.
package main

import (
	"crypto/tls"
	"crypto/x509"
	"flag"
	"log"
	"net"
	"os"
	"path/filepath"
	"syscall"
	"time"

	"gtrader/manager/internal/archivefeed"
)

func main() {
	if len(os.Args) > 1 && os.Args[1] == "capture" {
		if err := captureWorker(os.Args[2:]); err != nil {
			log.Fatal(err)
		}
		return
	}

	spool := flag.String("spool", "", "private persistent queue for this watcher")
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

	dir, e := filepath.EvalSymlinks(*spool)
	if e != nil || dir != *spool || !filepath.IsAbs(dir) || dir == *root {
		log.Fatal("private spool required")
	}
	st, e := os.Stat(dir)
	if e != nil || !st.IsDir() || st.Mode().Perm()&0077 != 0 {
		log.Fatal("private spool required")
	}
	lock, e := os.Open(dir)
	if e != nil {
		log.Fatal(e)
	}
	defer lock.Close()
	if syscall.Flock(int(lock.Fd()), syscall.LOCK_EX|syscall.LOCK_NB) != nil {
		log.Fatal("watcher already active")
	}
	boot, e := bootKey(filepath.Dir(dir))
	if e != nil {
		log.Fatal(e)
	}
	go deliver(dir, boot, func(path string) error {
		if *push == "" {
			a, b := net.Pipe()
			defer a.Close()
			done := make(chan error, 1)
			go func() { defer b.Close(); done <- archivefeed.Accept(*root, archivefeed.Link{Conn: b}, *budget) }()
			e := archivefeed.Forward(path, archivefeed.Link{Conn: a}, *budget)
			a.Close()
			if err := <-done; err != nil {
				return err
			}
			return e
		}
		conn, e := tls.DialWithDialer(&net.Dialer{Timeout: 5 * time.Second}, "tcp", *push, cfg)
		if e != nil {
			return e
		}
		defer conn.Close()
		return archivefeed.Forward(path, archivefeed.Link{Conn: conn}, *budget)
	})
	log.Fatal(watch(*ownerPath, *digest, boot, func(o *owner) error { return o.launch(dir, *budget) }))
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
			if err := room(root, budget); err != nil {
				log.Print(err)
				return
			}
			if err := archivefeed.Accept(root, archivefeed.Link{Conn: conn}, budget); err != nil {
				log.Printf("unverified batch: %v", err)
				return
			}

		}()
	}
}

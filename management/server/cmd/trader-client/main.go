// trader-client is the native login and isolated admission client. It binds
// the proof to a local network interface. VPN users can select an active
// interface by name. Raw addresses and session tokens are never CLI inputs.
package main

import (
	"bufio"
	"bytes"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"encoding/base64"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"gtrader/manager/internal/traderlogin"
	"io"
	"net"
	"net/http"
	"os"
	"slices"
	"strings"
	"time"
)

func interfaceMAC(addr net.Addr, name string) string {
	local, ok := addr.(*net.TCPAddr)
	if !ok {
		return ""
	}
	devices, err := net.Interfaces()
	if err != nil {
		return ""
	}
	var found string
	for _, dev := range devices {
		if name != "" && dev.Name != name {
			continue
		}
		if dev.Flags&net.FlagRunning == 0 || dev.Flags&net.FlagUp == 0 || dev.Flags&net.FlagLoopback != 0 || len(dev.HardwareAddr) != 6 {
			continue
		}
		addrs, err := dev.Addrs()
		if err != nil {
			continue
		}
		for _, a := range addrs {
			ip, ok := a.(*net.IPNet)
			if !ok {
				continue
			}
			if name != "" {
				if ip.IP.IsGlobalUnicast() {
					return strings.ToUpper(dev.HardwareAddr.String())
				}
				continue
			}
			if !ip.IP.Equal(local.IP) || local.Zone != "" && local.Zone != dev.Name {
				continue
			}
			if found != "" {
				return ""
			}
			found = strings.ToUpper(dev.HardwareAddr.String())
		}
	}
	return found
}

func identity(file string, enroll bool) (ed25519.PrivateKey, error) {
	if enroll {
		_, key, err := ed25519.GenerateKey(rand.Reader)
		if err != nil {
			return nil, err
		}
		f, err := os.OpenFile(file, os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0600)
		if err == nil {
			_, err = f.Write(key.Seed())
			closed := f.Close()
			if err != nil {
				return nil, err
			}
			return key, closed
		}
		if !os.IsExist(err) {
			return nil, err
		}
	}
	st, err := os.Lstat(file)
	if err != nil || !st.Mode().IsRegular() || st.Mode().Perm()&0077 != 0 || st.Size() != ed25519.SeedSize {
		return nil, errors.New("请使用本机私有身份文件，首次运行加 -enroll")
	}
	b, err := os.ReadFile(file)
	if err != nil || len(b) != ed25519.SeedSize {
		return nil, errors.New("身份文件不可用")
	}
	return ed25519.NewKeyFromSeed(b), nil
}

func run() error {
	nic := flag.String("interface", "", "VPN 可指定本机活跃网卡名称")
	host := flag.String("server", "", "管理服务 TLS 主机和端口")
	trader := flag.String("trader", "", "交易员编号")
	file := flag.String("identity", "", "交易员本机身份文件")
	enroll := flag.Bool("enroll", false, "创建或读取身份，只显示登记信息")
	ca := flag.String("ca", "", "测试环境 CA 证书")
	simulate := flag.Bool("simulate", false, "从标准输入读取离线联验 JSON")
	book := flag.String("book", "", "登录显示的模拟账簿编号")
	request := flag.String("request", "", "本交易员的唯一委托请求编号")
	control := flag.String("orders", "", "查询 query、发起撤单 cancel、累计成交 fill、模拟撤余确认 confirm")
	row := flag.Int("row", 0, "原请求行号，从 1 开始")
	filled := flag.Int("filled", -1, "原委托累计成交手数，撤余前未成交填 0")
	strategy := flag.String("strategy", "", "仅查询本人的指定策略编号")
	offset := flag.Int("offset", 0, "查询时跳过的本人委托笔数")
	flag.Parse()
	if *strategy != "" && *control != "query" {
		return errors.New("-strategy 仅用于 -orders query")
	}
	if *control != "" {
		if *simulate || *enroll || *book == "" || !slices.Contains([]string{"query", "cancel", "confirm", "fill"}, *control) ||
			*control != "query" && (*request == "" || *row < 1 || *offset != 0) ||
			*control == "confirm" && *filled < 0 || *control == "fill" && *filled <= 0 || *control != "confirm" && *control != "fill" && *filled != -1 {
			return errors.New("请核对 -orders 操作与 -book，回报须给出原 -request 和 -row，成交及撤余确认须指定累计 -filled")
		}
	} else if *row != 0 || *filled != -1 || *offset != 0 {
		return errors.New("请指定 -orders 操作")
	}
	if *host == "" || *trader == "" || *file == "" || strings.ContainsAny(*host, "/?#@") {
		return errors.New("需要 -server host:port -trader 编号 -identity 文件")
	}
	cfg := &tls.Config{MinVersion: tls.VersionTLS12}
	if *ca != "" {
		b, err := os.ReadFile(*ca)
		if err != nil {
			return err
		}
		cfg.RootCAs = x509.NewCertPool()
		if !cfg.RootCAs.AppendCertsFromPEM(b) {
			return errors.New("CA 证书无效")
		}
	}
	var batch json.RawMessage
	if *simulate && !*enroll {
		if *book == "" || *request == "" {
			return errors.New("请先登录核对账簿，再指定 -book 和 -request")
		}
		b, err := io.ReadAll(io.LimitReader(os.Stdin, 131073))
		if err != nil || len(b) > 131072 || !json.Valid(b) {
			return errors.New("请提供有效的离线联验 JSON（最多 128 KiB）")
		}
		batch = b
	}
	conn, err := tls.DialWithDialer(&net.Dialer{Timeout: 10 * time.Second}, "tcp", *host, cfg)
	if err != nil {
		return err
	}
	defer conn.Close()
	mac := interfaceMAC(conn.LocalAddr(), *nic)
	if *nic != "" && mac == "" {
		return errors.New("指定的本机网卡不可用")
	}
	key, err := identity(*file, *enroll)
	if err != nil {
		return err
	}
	if *enroll {
		fmt.Printf("交易员 %s\n客户端公钥 %s\n", *trader, base64.StdEncoding.EncodeToString(key.Public().(ed25519.PublicKey)))
		if mac == "" {
			return errors.New("当前连接未识别到唯一网卡，VPN 请用 -interface 指定本机活跃网卡")
		}
		fmt.Println("MAC", mac)
		return nil
	}
	r := bufio.NewReader(conn)
	post := func(path string, data any, token string) ([]byte, error) {
		body, err := json.Marshal(data)
		if err != nil {
			return nil, err
		}
		req, err := http.NewRequest("POST", "https://"+*host+"/api/trader/"+path, bytes.NewReader(body))
		if err != nil {
			return nil, err
		}
		req.Header.Set("Content-Type", "application/json")
		req.Header.Set("X-GTrader-Request", "1")
		if token != "" {
			req.Header.Set("X-Trading-Book", *book)
			req.Header.Set("X-Order-Request", *request)
			req.Header.Set("Authorization", "Bearer "+token)
		}
		if err = conn.SetDeadline(time.Now().Add(30 * time.Second)); err != nil {
			return nil, err
		}
		if err = req.Write(conn); err != nil {
			return nil, err
		}
		res, err := http.ReadResponse(r, req)
		if err != nil {
			return nil, err
		}
		defer res.Body.Close()
		if token != "" && res.StatusCode != 200 {
			return nil, fmt.Errorf("模拟请求未获成功回执，HTTP %d，请核对原账簿和请求编号，勿换号重发", res.StatusCode)
		}
		if res.StatusCode != 200 {
			return nil, fmt.Errorf("%s 未通过，HTTP %d，请核对身份、网卡与账户授权", path, res.StatusCode)
		}
		return io.ReadAll(io.LimitReader(res.Body, 1<<20))
	}
	b, err := post("login", traderlogin.Sign(*trader, mac, key), "")
	if err != nil {
		return err
	}
	var s struct {
		Book      string
		Preferred string
		Expires   time.Time
		Token     string
		Accounts  []string
		Day       string
	}
	if json.Unmarshal(b, &s) != nil || s.Book == "" || s.Token == "" || len(s.Accounts) == 0 {
		return errors.New("登录回执不完整")
	}
	fmt.Fprintf(os.Stderr, "离线登录成功 · %s · 交易日 %s · 账户 %s\n", *trader, s.Day, strings.Join(s.Accounts, ", "))
	if s.Preferred != "" {
		fmt.Fprintln(os.Stderr, "默认子账户", s.Preferred)
	}
	fmt.Fprintln(os.Stderr, "本次会话截止", s.Expires.UTC().Format(time.RFC3339))
	fmt.Fprintln(os.Stderr, "模拟账簿", s.Book)
	if *simulate || *control != "" {
		if s.Book != *book {
			return errors.New("模拟账簿已变化，未提交，请先核账")
		}
		if *simulate {
			batch, err = resolvePreferred(batch, s.Preferred, s.Accounts)
			if err != nil {
				return err
			}
			b, err = post("simulate", batch, s.Token)
		} else {
			q := map[string]any{"action": *control, "request": *request, "row": *row, "offset": *offset}
			if *strategy != "" {
				q["strategy"] = *strategy
			}
			if *control == "confirm" || *control == "fill" {
				q["filled"] = *filled
			}
			b, err = post("orders", q, s.Token)
		}
		if err != nil {
			return err
		}
		var receipt struct {
			Book, Request string
			Offline       bool
		}
		if json.Unmarshal(b, &receipt) != nil || receipt.Book != *book || receipt.Request != *request || !receipt.Offline {
			return errors.New("回执不匹配，请核对原请求，勿换号重发")
		}
		fmt.Println(string(b))
	}
	return nil
}
func main() {
	if err := run(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

// Only the explicit marker follows the signed-in trader's preference. Blank
// or stale identifiers must never silently route to a different account.
func resolvePreferred(body json.RawMessage, preferred string, accounts []string) (json.RawMessage, error) {
	if !bytes.Contains(body, []byte("@default")) {
		return body, nil
	}
	var envelope map[string]json.RawMessage
	var orders []map[string]json.RawMessage
	if json.Unmarshal(body, &envelope) != nil || json.Unmarshal(envelope["orders"], &orders) != nil {
		return nil, errors.New("请核对委托列表")
	}
	for _, order := range orders {
		var id string
		if json.Unmarshal(order["account"], &id) != nil || id != "@default" {
			continue
		}
		if preferred == "" || !slices.Contains(accounts, preferred) {
			return nil, errors.New("没有有效默认子账户，请指定已授权账户")
		}
		order["account"], _ = json.Marshal(preferred)
	}
	envelope["orders"], _ = json.Marshal(orders)
	return json.Marshal(envelope)
}

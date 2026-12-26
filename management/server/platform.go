package main

import (
	"context"
	_ "embed"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials/insecure"
	"google.golang.org/protobuf/proto"
	"gtrader/manager/bridge"
)

//go:embed platform.sql
var platformSchema string

type platformRecord struct {
	Day         string           `json:"day"`
	By          string           `json:"by"`
	Reason      string           `json:"reason"`
	RequestedAt time.Time        `json:"requestedAt"`
	ObservedAt  *time.Time       `json:"observedAt"`
	State       string           `json:"state"`
	Evidence    *bridge.Snapshot `json:"evidence"`
}

func registerPlatform(g *gin.RouterGroup, a accounts) {
	r := g.Group("/platform", require("monitor.read"), entireScope)
	r.GET("", a.platformList)
	r.POST("/capture", require("platform.run"), a.platformCapture)
	r.POST("/observe", require("platform.run"), a.platformCapture)
}
func platformSocket() string {
	path := os.Getenv("MANAGER_BRIDGE_SOCKET")
	if !filepath.IsAbs(path) || filepath.Base(path) != "offline.sock" {
		return ""
	}
	info, err := os.Lstat(filepath.Dir(path))
	if err != nil || !info.IsDir() || info.Mode().Perm()&0077 != 0 {
		return ""
	}
	entry, err := os.Lstat(path)
	if err != nil || entry.Mode()&os.ModeSocket == 0 {
		return ""
	}
	return path
}

var errNoSource = errors.New("无法确认独立离线模拟源，请保留冻结并查证")

func bridgeConnection() (*grpc.ClientConn, error) {
	path := platformSocket()
	if path == "" {
		return nil, errNoSource
	}
	return grpc.NewClient("unix://"+path, grpc.WithTransportCredentials(insecure.NewCredentials()), grpc.WithDisableRetry(),
		grpc.WithDefaultCallOptions(grpc.MaxCallRecvMsgSize(4096)))
}

const platformProjection = `to_char(day,'YYYY-MM-DD'),requested_by,reason,requested_at,observed_at,state,evidence`

func (a accounts) platformList(c *gin.Context) {
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	rows, err := a.db.Query(c.Request.Context(), "SELECT "+platformProjection+" FROM manager_platform ORDER BY day DESC LIMIT $1 OFFSET $2", size+1, offset)
	if err != nil {
		internal(c, err)
		return
	}
	records, err := pgx.CollectRows(rows, pgx.RowToStructByPos[platformRecord])
	if err != nil {
		internal(c, err)
		return
	}
	for i := range records {
		records[i].Reason = auditText(records[i].Reason)
	}
	c.JSON(200, gin.H{"items": records[:min(size, len(records))], "more": len(records) > size, "configured": platformSocket() != ""})
}

// Verify all immutable terms, including the exact cutoff. A later observation
// may only change the consumer status and its own receipt.
func samePlatformProof(a, b *bridge.Snapshot) bool {
	if a == nil || b == nil {
		return false
	}
	prior := proto.Clone(a).(*bridge.Snapshot)
	prior.State, prior.Receipt = b.State, b.Receipt
	return proto.Equal(prior, b)
}

func platformTrade(day string, s *bridge.Snapshot) (platformFrame, error) {
	if err := bridge.Check(s, day); err != nil {
		return platformFrame{}, err
	}
	stamp := strings.ReplaceAll(day, "-", "")
	// The simulation clock uses relative ticks. A fixed 10:00 synthetic local
	// display time is metadata, never an observed exchange timestamp.
	at, err := marketInstant("America/New_York", day, "10:00")
	if err != nil {
		return platformFrame{}, err
	}
	zone, err := time.LoadLocation("America/New_York")
	if err != nil {
		return platformFrame{}, err
	}
	return platformFrame{ID: "MEM-" + stamp + "-1", Account: "8001012", Day: day, Market: "SIMX", Product: "DEMO", Contract: "DEMO99",
		Strategy: "MEMSIM", Order: fmt.Sprintf("O-%s-%d", stamp, s.Order), Fill: fmt.Sprintf("F-%s-%d", stamp, s.Fill), Price: fmt.Sprint(s.Price),
		Side: "买开", At: at.In(zone).Format(time.RFC3339), Lots: int(s.Lots), Cutoff: int64(s.Cutoff)}, nil
}

func (a accounts) platformCapture(c *gin.Context) {
	var req struct {
		Day    string `json:"day"`
		Reason string `json:"reason"`
	}
	if !readBody(c, &req) {
		return
	}
	req.Reason = strings.TrimSpace(req.Reason)
	if !opsDate(req.Day) || !strings.HasPrefix(req.Day, "20") || !validText(req.Reason, 200) {
		fail(c, 400, "请核对模拟交易日与原因")
		return
	}
	conn, err := bridgeConnection()
	if err != nil {
		fail(c, 503, errNoSource.Error())
		return
	}
	defer conn.Close()
	ctx, cancel := context.WithTimeout(c.Request.Context(), 22*time.Second)
	defer cancel()
	user := actor(c).Username
	capture := strings.HasSuffix(c.FullPath(), "/capture")
	if capture {
		err = pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
			cmd, e := tx.Exec(ctx, "INSERT INTO manager_platform(day,requested_by,reason) VALUES($1,$2,$3) ON CONFLICT DO NOTHING", req.Day, user, req.Reason)
			if e != nil {
				return e
			}
			if cmd.RowsAffected() != 1 {
				return errNoSource
			}
			return audit(ctx, tx, user, "登记离线投影意图", req.Day, req.Reason, nil, gin.H{"state": "unknown"})
		})
		if errors.Is(err, errNoSource) {
			fail(c, 409, "该日已有接入记录，只能查证原结果")
			return
		}
		if err != nil {
			internal(c, err)
			return
		}
	} else {
		var exists bool
		if err = a.db.QueryRow(ctx, "SELECT EXISTS (SELECT FROM manager_platform WHERE day=$1)", req.Day).Scan(&exists); err != nil {
			internal(c, err)
			return
		}
		if !exists {
			fail(c, 404, "缺少该日接入意图")
			return
		}
	}
	client := bridge.NewOfflineClient(conn)
	var snapshot *bridge.Snapshot
	command := &bridge.Command{Day: req.Day}
	if capture {
		snapshot, err = client.Capture(ctx, command)
	} else {
		snapshot, err = client.Observe(ctx, command)
	}
	if err != nil {
		fail(c, 409, errNoSource.Error())
		return
	}
	frame, err := platformTrade(req.Day, snapshot)
	if err != nil {
		fail(c, 409, "平台证据不一致，隔离该日数据")
		return
	}
	err = pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		var raw []byte
		if err := tx.QueryRow(ctx, "SELECT evidence FROM manager_platform WHERE day=$1 FOR UPDATE", req.Day).Scan(&raw); err != nil {
			return err
		}
		var previous *bridge.Snapshot
		if raw != nil {
			if json.Unmarshal(raw, &previous) != nil || !samePlatformProof(previous, snapshot) ||
				previous.State == "confirmed" && !proto.Equal(previous, snapshot) {
				return errNoSource
			}
		}
		if err := ingestPlatformTrade(ctx, tx, frame); err != nil {
			return err
		}
		if _, err := tx.Exec(ctx, "UPDATE manager_platform SET evidence=$1,observed_at=clock_timestamp(),state=$2 WHERE day=$3", snapshot, snapshot.State, req.Day); err != nil {
			return err
		}
		return audit(ctx, tx, user, "核对离线平台投影", req.Day, req.Reason, previous, snapshot)
	})
	if err != nil {
		if errors.Is(err, errNoSource) || errors.Is(err, errTradeFrame) {
			fail(c, 409, "平台投影冲突，保留冻结")
			return
		}
		internal(c, err)
		return
	}
	c.JSON(200, gin.H{"frame": frame, "evidence": snapshot})
}

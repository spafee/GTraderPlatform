// GTrader Manager serves a standalone, loopback-only simulation. It has no
// credentials, network client or command channel for a trading gateway.
package main

import (
	"context"
	_ "embed"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

//go:embed core.sql
var coreSchema string

func initialize(ctx context.Context, db *pgxpool.Pool) error {
	return pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
		// Serialize schema initialization for local server and worker starts.
		if _, err := tx.Exec(ctx, "SELECT pg_advisory_xact_lock(197713, 1)"); err != nil {
			return err
		}
		for _, ddl := range []string{coreSchema, opsSchema, auditExtraSchema, accessSchema, rateSchema, mandateSchema, fundSchema, reconcileSchema, tradeSchema, riskSchema, platformSchema, releaseSchema, settlementSchema, rollSchema, policySchema, monitorSchema, reportSchema, telemetrySchema, marketScheduleSchema, revisionSchema, portfolioSchema} {
			if _, err := tx.Exec(ctx, ddl); err != nil {
				return err
			}
		}
		return nil
	})
}

func fail(c *gin.Context, code int, message string) {
	c.AbortWithStatusJSON(code, gin.H{"error": message})
}

func internal(c *gin.Context, err error) {
	// Keep database details out of API responses.
	log.Printf("manager %s: %T", c.FullPath(), err)
	fail(c, http.StatusInternalServerError, "服务暂不可用，请核对最新状态")
}

func readBody(c *gin.Context, value any) bool {
	decoder := json.NewDecoder(c.Request.Body)
	decoder.DisallowUnknownFields()
	if decoder.Decode(value) != nil || decoder.Decode(new(any)) != io.EOF {
		fail(c, 400, "请求格式无效")
		return false
	}
	return true
}

func router(db *pgxpool.Pool, auth *sessions, web string) *gin.Engine {
	r := gin.New()
	r.Use(gin.CustomRecovery(func(c *gin.Context, _ any) { fail(c, 500, "服务异常") }))
	if web != "" {
		r.Static("/assets", filepath.Join(web, "assets"))
		r.StaticFile("/", filepath.Join(web, "index.html"))
	}
	api := r.Group("/api", auditContext(db), func(c *gin.Context) {
		c.Header("Cache-Control", "no-store")
		c.Header("X-Content-Type-Options", "nosniff")
		// No CORS. Browsers must perform a preflight for this custom header.
		if c.Request.Method != http.MethodGet {
			if c.GetHeader("X-GTrader-Request") != "1" || c.ContentType() != "application/json" {
				fail(c, 403, "请求来源或格式无效")
				return
			}
			limit := int64(16 << 10)
			path := c.FullPath()
			switch {
			case strings.HasPrefix(path, "/api/market-schedule/portfolio"):
				limit = 1 << 20
			case strings.HasPrefix(path, "/api/funds/"), strings.HasPrefix(path, "/api/reconcile/"):
				limit = 256 << 10
			case strings.HasPrefix(path, "/api/risk/"), strings.HasPrefix(path, "/api/trading/"), path == "/api/accounts/batch", strings.HasPrefix(path, "/api/mandates"), strings.HasPrefix(path, "/api/rates"):
				limit = 128 << 10
			case path == "/api/ops/:kind/import/preview", path == "/api/ops/:kind/import/apply":
				limit = 4 << 20
			}
			c.Request.Body = http.MaxBytesReader(c.Writer, c.Request.Body, limit)
		}
	})
	api.POST("/login", auth.login)
	secured := api.Group("", auth.authenticate)
	secured.GET("/live", auth.live)
	secured.GET("/me", func(c *gin.Context) { c.JSON(200, actor(c)) })
	secured.POST("/logout", auth.logout)
	registerAccess(secured, auth)
	a := accounts{db}
	registerAccountAdmin(secured, a)
	registerRates(secured, db)
	registerMandates(secured, a)
	registerFunds(secured, db)
	registerLedger(secured, a)
	registerReconcile(secured, db)
	registerTrading(secured, db)
	registerRisk(secured, db)
	registerPlatform(secured, a)
	registerRelease(secured, a)
	registerSettlement(secured, db)
	registerRollover(secured, db)
	registerMarketSchedule(secured, db)
	registerPolicy(secured, db)
	registerMonitor(secured, db)
	registerReports(secured, db)
	secured.GET("/approvals", a.approvals)
	secured.GET("/monitor/runtime", entireScope, require("monitor.read"), a.runtimeStatus)
	secured.GET("/accounts", require("accounts.read"), a.list)
	secured.GET("/trades", require("accounts.read"), require("trades.read"), a.trades)
	secured.GET("/accounts/export", require("accounts.read"), require("accounts.export"), a.export)
	secured.POST("/accounts", require("accounts.read"), require("accounts.write"), a.create)
	secured.PUT("/accounts/:id", require("accounts.read"), require("accounts.write"), a.update)
	secured.GET("/audit", require("audit.read"), entireScope, a.history)
	registerOps(secured, db)
	registerBulk(secured, db)
	secured.GET("/market-clock", require("reference.read"), a.marketClock)
	return r
}

func run() error {
	mode := os.Getenv("MANAGER_MODE")
	if mode != "" && mode != "worker" && mode != "api" && mode != "migrate" && mode != "settlement" {
		return errors.New("invalid MANAGER_MODE")
	}
	serve := mode == "" || mode == "api"
	lifecycle, shutdown := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer shutdown()
	dsn := os.Getenv("DATABASE_URL")
	if dsn == "" {
		return errors.New("set DATABASE_URL to a dedicated offline PostgreSQL database")
	}
	admin, viewer := os.Getenv("MANAGER_ADMIN_PASSWORD"), os.Getenv("MANAGER_VIEWER_PASSWORD")
	if serve && (admin == viewer || len(admin) < 12 || len(viewer) < 12 || len(admin) > 72 || len(viewer) > 72) {
		return errors.New("set separate MANAGER_ADMIN_PASSWORD and MANAGER_VIEWER_PASSWORD values of 12–72 bytes")
	}
	ctx, cancel := context.WithTimeout(lifecycle, 60*time.Second)
	defer cancel()
	db, err := pgxpool.New(ctx, dsn)
	if err != nil {
		return errors.New("invalid DATABASE_URL")
	}
	defer db.Close()

	if mode == "" || mode == "migrate" {
		if err = initialize(ctx, db); err != nil {
			return fmt.Errorf("initialize manager schema: %w", err)
		}
		if mode == "migrate" {
			return nil
		}
	} else {
		// Fail early when a separate deployment has not run migrations.
		if _, err = db.Exec(ctx, "SELECT 1 FROM manager_runtime_samples LIMIT 0"); err != nil {
			return errors.New("initialize the offline database with MANAGER_MODE=migrate")
		}
	}
	if mode == "" || mode == "worker" {
		stopWorkers := workers(lifecycle, db, operatorJobs()...)
		defer stopWorkers()
	}
	// In split deployments the settlement process has no API and runs no
	// clock, upload or export jobs. Local standalone mode still uses a private pool.
	if mode == "settlement" || (mode == "" || mode == "worker") && os.Getenv("MANAGER_SEPARATE_SETTLEMENT") != "1" {
		cfg := db.Config()
		cfg.MaxConns = 3
		cfg.MinConns = 0
		cold, e := pgxpool.NewWithConfig(lifecycle, cfg)
		if e != nil {
			return e
		}
		defer cold.Close()
		stopCalculations := workers(lifecycle, cold, calculationJobs()...)
		defer stopCalculations()
	}
	if !serve {
		<-lifecycle.Done()
		return nil
	}
	auth, err := newSessions(db, admin, viewer)
	if err != nil {
		return err
	}
	// Heartbeat is collected in the actual API process even with a separate worker.
	stopHeartbeat := workers(lifecycle, db, scheduledJob{"monitor", 30 * time.Second, 10 * time.Second, runMonitor})
	defer stopHeartbeat()
	gin.SetMode(gin.ReleaseMode)
	srv := http.Server{
		Addr:              "127.0.0.1:8080",
		Handler:           router(db, auth, "../web/dist"),
		ReadHeaderTimeout: 5 * time.Second, ReadTimeout: 15 * time.Second,
		WriteTimeout: 30 * time.Second, IdleTimeout: 60 * time.Second,
	}
	if port := os.Getenv("MANAGER_LOCAL_PORT"); port != "" {
		n, e := strconv.Atoi(port)
		if e != nil || n < 1024 || n > 65535 || strconv.Itoa(n) != port {
			return errors.New("invalid MANAGER_LOCAL_PORT")
		}
		srv.Addr = "127.0.0.1:" + port
	}
	if os.Getenv("MANAGER_CONTAINER") == "1" {
		srv.Addr = "0.0.0.0:8080"
	}
	closed := make(chan struct{})
	go func() {
		defer close(closed)
		<-lifecycle.Done()
		drain, done := context.WithTimeout(context.Background(), 8*time.Second)
		defer done()
		_ = srv.Shutdown(drain)
	}()
	log.Printf("offline manager listening at http://%s", srv.Addr)
	err = srv.ListenAndServe()
	if errors.Is(err, http.ErrServerClosed) {
		<-closed
		return nil
	}
	return err
}

func main() {
	if err := run(); err != nil {
		log.Fatal(err)
	}
}

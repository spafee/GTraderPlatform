// GTrader Manager serves a standalone, loopback-only simulation. It has no
// credentials, network client or command channel for a trading gateway.
package main

import (
	"context"
	"embed"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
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

//go:embed allocation.sql
var allocationSchema string

//go:embed core.sql
var coreSchema string

//go:embed fixtures/*.sql
var samples embed.FS

// A database belongs to exactly one profile. Never silently seed or
// reinterpret an existing offline ledger as an empty operating database.
func profile() (string, error) {
	switch os.Getenv("MANAGER_DATA_PROFILE") {
	case "", "empty":
		return "empty", nil
	case "runtime":
		return "runtime", nil
	case "demo":
		return "demo", nil
	default:
		return "", errors.New("invalid MANAGER_DATA_PROFILE")
	}
}

const schemaVersion = 33

func verifyProfile(ctx context.Context, db *pgxpool.Pool, expected string) error {
	var name string
	var version int
	if err := db.QueryRow(ctx, "SELECT profile,version FROM manager_installation WHERE singleton").Scan(&name, &version); err != nil {
		return err
	}
	if name != expected || version != schemaVersion {
		return errors.New("manager data profile or schema version mismatch")
	}
	return nil
}

func initialize(ctx context.Context, db *pgxpool.Pool) error {
	mode, err := profile()
	if err != nil {
		return err
	}
	return pgx.BeginFunc(ctx, db, func(tx pgx.Tx) error {
		// Serialize schema initialization for local server and worker starts.
		if _, err := tx.Exec(ctx, "SELECT pg_advisory_xact_lock(197713, 1)"); err != nil {
			return err
		}
		if _, err := tx.Exec(ctx, `CREATE TABLE IF NOT EXISTS manager_installation(
 singleton boolean PRIMARY KEY CHECK(singleton),
 profile text NOT NULL CHECK(profile IN ('empty','demo','runtime')),version integer NOT NULL)`); err != nil {
			return err
		}
		var existing string
		var version int
		err := tx.QueryRow(ctx, "SELECT profile,version FROM manager_installation WHERE singleton").Scan(&existing, &version)
		switch {
		case errors.Is(err, pgx.ErrNoRows):
			var legacy bool
			if err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT FROM pg_class WHERE relnamespace=current_schema()::regnamespace AND left(relname,8)='manager_' AND relkind IN ('r','p') AND relname<>'manager_installation')`).Scan(&legacy); err != nil {
				return err
			}
			if legacy && mode != "demo" {
				return errors.New("unclassified legacy manager schema requires explicit offline demo migration")
			}
			if _, err := tx.Exec(ctx, "INSERT INTO manager_installation VALUES(true,$1,1)", mode); err != nil {
				return err
			}
		case err != nil:
			return err
		case existing != mode || (version < 1 || version > schemaVersion):
			return errors.New("manager data profile or schema version mismatch")
		}
		for _, part := range []struct{ ddl, fixture string }{
			{coreSchema, "core"}, {opsSchema, "ops"}, {auditExtraSchema, ""}, {accessSchema, ""}, {rateSchema, ""}, {mandateSchema, ""}, {fundSchema, "fund"}, {reconcileSchema, ""}, {tradeSchema, "trade_schema"}, {riskSchema, "risk"}, {platformSchema, ""}, {releaseSchema, ""}, {settlementSchema, ""}, {rollSchema, "roll"}, {policySchema, ""}, {monitorSchema, ""}, {reportSchema, ""}, {telemetrySchema, ""}, {marketScheduleSchema, ""}, {revisionSchema, ""}, {portfolioSchema, ""}, {traceSchema, ""}, {v2SQL, ""}, {allocationSchema, ""}, {topologySchema, ""},
		} {
			ddl := part.ddl
			if mode == "demo" && part.fixture != "" {
				data, err := samples.ReadFile("fixtures/" + part.fixture + ".sql")
				if err != nil {
					return err
				}
				ddl += "\n" + string(data)
			}
			if _, err := tx.Exec(ctx, ddl); err != nil {
				return err
			}
		}
		if version < 22 {
			if _, err = tx.Exec(ctx, `INSERT INTO manager_ops_priceinput(contract,day,prevclose,prevsettle,settlement,version)
 SELECT contract,day,prevclose,prevsettle,settlement,version FROM manager_ops_price ON CONFLICT DO NOTHING`); err != nil {
				return err
			}
		}
		_, err = tx.Exec(ctx, "UPDATE manager_installation SET version=$1 WHERE singleton AND version<$1", schemaVersion)
		return err
	})
}

func fail(c *gin.Context, code int, message string) {
	c.AbortWithStatusJSON(code, gin.H{"error": message})
}

func internal(c *gin.Context, err error) {
	// Keep database details out of API responses.
	log.Printf("manager %s request=%s: %T", c.FullPath(), requestID(c.Request.Context()), err)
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
	return routerWithDesk(db, auth, web, newTraderDesk(accounts{db}))
}
func routerWithDesk(db *pgxpool.Pool, auth *sessions, web string, desk *traderDesk) *gin.Engine {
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
			case path == "/api/market-schedule/portfolio/families", path == "/api/counter-accounts/statement", strings.HasPrefix(path, "/api/market-schedule/portfolio"):
				limit = 1 << 20
			case strings.HasPrefix(path, "/api/funds/"), strings.HasPrefix(path, "/api/reconcile/"):
				limit = 256 << 10
			case path == "/api/trader/simulate", strings.HasPrefix(path, "/api/risk/"), strings.HasPrefix(path, "/api/trading/"), path == "/api/accounts/batch", strings.HasPrefix(path, "/api/mandates"), strings.HasPrefix(path, "/api/rates"):
				limit = 128 << 10
			case path == "/api/ops/:kind/import/preview", path == "/api/ops/:kind/import/apply":
				limit = 4 << 20
			}
			c.Request.Body = http.MaxBytesReader(c.Writer, c.Request.Body, limit)
		}
	})
	// The separate service has no account mutations or operator login.
	// An export can only enqueue facts from the published picture.
	if os.Getenv("MANAGER_MODE") == "trader" || os.Getenv("MANAGER_SEPARATE_TRADER") != "1" {
		api.POST("/trader/login", traderBusinessDay, desk.traderLogin)
		api.POST("/trader/simulate", traderBusinessDay, desk.traderAdmission)
		api.POST("/trader/orders", traderBusinessDay, desk.traderOrders)
		api.POST("/mandates/trading-book/export", auth.authenticate, requireAdmin, traderBusinessDay, entireScope, require("accounts.read"), require("mandates.read"), require("funds.read"), require("rates.read"), require("trades.read"), require("risk.read"), require("report.read"), require("report.export"), desk.exportPerformance)
		api.GET("/mandates/trading-book", auth.authenticate, requireAdmin, traderBusinessDay, entireScope, require("accounts.read"), require("mandates.read"), require("funds.read"), require("rates.read"), require("trades.read"), desk.tradingBook)
	}
	if os.Getenv("MANAGER_MODE") == "trader" {
		return r
	}
	api.POST("/login", auth.login)
	secured := api.Group("", auth.authenticate)
	secured.GET("/live", auth.live)
	secured.GET("/monitor/settled-batch", requireAdmin, auth.settledBatch)
	secured.GET("/monitor/archive-events", requireAdmin, auth.archiveEvents)
	secured.GET("/uat/orders", requireAdmin, auth.uatOrders)
	secured.GET("/me", func(c *gin.Context) { c.JSON(200, actor(c)) })
	secured.POST("/logout", auth.logout)
	secured.GET("/mfa", auth.factorStatus)
	secured.POST("/mfa", auth.changeFactor)
	registerAccess(secured, auth)
	a := accounts{db}
	observations := secured.Group("", func(c *gin.Context) {
		if mode, _ := profile(); mode == "runtime" && actor(c).Role == "operator" {
			fail(c, 403, "管理组无权读取运行明细")
		}
	})
	observations.GET("/monitor/events", entireScope, require("monitor.read"), require("trades.read"), require("accounts.read"), require("funds.read"), a.events)
	observations.GET("/monitor/evidence", entireScope, require("monitor.read"), require("trades.read"), require("accounts.read"), require("funds.read"), a.evidence)
	observations.GET("/monitor/runtime", entireScope, require("monitor.read"), a.runtimeStatus)
	secured.GET("/audit/price", require("audit.read"), entireScope, require("reference.read"), a.priceTrace)
	secured.GET("/audit/market-rule", require("audit.read"), entireScope, require("monitor.read"), require("reference.read"), a.ruleTrace)
	secured.GET("/audit/trace", require("audit.read"), entireScope, a.trace)
	secured.GET("/audit", require("audit.read"), entireScope, a.history)
	if mode, _ := profile(); mode == "runtime" {
		registerRun(secured, a)
		// The business ledger and the trade evidence have independent identity spaces.
		secured = secured.Group("", func(c *gin.Context) {
			if actor(c).RunAccount {
				fail(c, 403, "单户登录仅可查询本批次核账")
				return
			}
			if runtimeDay == "" {
				fail(c, 404, "尚未建立核账业务日")
				return
			}
			if c.Request.Method != http.MethodGet {
				release, err := guardCut(c.Request.Context())
				if err != nil {
					fail(c, 409, "运行截止已变化或未决，暂停办理")
					return
				}
				defer release()
				c.Next()
			}
		})
	}
	registerAccountAdmin(secured, a)
	registerTopology(secured, a)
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
	secured.GET("/account-tree", require("accounts.read"), a.accountTree)
	secured.GET("/account-view", require("accounts.read"), a.viewSettings)
	secured.PUT("/account-view", require("accounts.read"), a.viewSettings)
	secured.GET("/accounts", require("accounts.read"), a.list)
	if mode, _ := profile(); mode != "runtime" {
		secured.GET("/trades", require("accounts.read"), require("trades.read"), a.trades)
	}
	secured.GET("/accounts/export", require("accounts.read"), require("accounts.export"), a.export)
	secured.POST("/accounts", require("accounts.read"), require("accounts.write"), a.create)
	secured.PUT("/accounts/:id", require("accounts.read"), require("accounts.write"), a.update)
	registerOps(secured, db)
	registerBulk(secured, db)
	secured.GET("/market-clock", require("reference.read"), a.marketClock)
	return r
}

func run() error {
	dataProfile, err := profile()
	if err != nil {
		return err
	}
	mode := os.Getenv("MANAGER_MODE")
	if mode != "" && mode != "worker" && mode != "api" && mode != "trader" && mode != "migrate" && mode != "settlement" && mode != "inspect" && mode != "snapshot" && mode != "rehearse" {
		return errors.New("invalid MANAGER_MODE")
	}
	if dataProfile == "empty" && mode != "migrate" {
		return errors.New("empty profile supports schema migration only until independent account and market sources are configured")
	}
	if dataProfile == "runtime" && mode != "migrate" {
		_, _, configured := runtimeSource()
		if !configured || (mode != "api" && mode != "trader" && mode != "worker" && mode != "settlement" && mode != "inspect") {
			return errors.New("runtime requires a named observation source and separate api, trader, worker, settlement or inspect process")
		}
	}
	traderOnly := mode == "trader"
	split := os.Getenv("MANAGER_SEPARATE_TRADER")
	if split != "" && split != "0" && split != "1" {
		return errors.New("invalid MANAGER_SEPARATE_TRADER")
	}
	if traderOnly && (os.Getenv("MANAGER_LOCAL_PORT") == "" || os.Getenv("MANAGER_CONTAINER") == "1") {
		return errors.New("trader requires a dedicated loopback MANAGER_LOCAL_PORT")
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
		if err = verifyProfile(ctx, db, dataProfile); err != nil {
			return fmt.Errorf("check MANAGER_DATA_PROFILE and run migration: %w", err)
		}
	}
	if dataProfile == "runtime" && (serve || traderOnly || mode == "worker" || mode == "settlement") {
		runGuards, err = jobPool(ctx, db, 12)
		if err != nil {
			return err
		}
		defer runGuards.Close()
		if err = bindRunDay(ctx, db); err != nil {
			return err
		}
	}
	if dataProfile == "runtime" && runtimeDay == "" && (traderOnly || mode == "settlement") {
		return fmt.Errorf("%s requires confirmed run", mode)
	}
	if dataProfile == "runtime" && runtimeDay == "" && mode == "worker" {
		stop := workers(lifecycle, db, scheduledJob{"runtime", 5 * time.Second, 4 * time.Second, sampleRuntime}, scheduledJob{"events", 5 * time.Second, 4 * time.Second, projectEvents})
		defer stop()
		<-lifecycle.Done()
		return nil
	}
	if mode == "snapshot" || mode == "rehearse" {
		return archiveMode(lifecycle, db, mode)
	}
	if mode == "inspect" {
		return inspectRun(lifecycle, db)
	}
	if mode == "" || mode == "worker" {
		control, e := jobPool(lifecycle, db, 8)
		if e != nil {
			return e
		}
		defer control.Close()
		analytics, e := jobPool(lifecycle, db, 2)
		if e != nil {
			return e
		}
		defer analytics.Close()
		stopAnalytics := electWorkers(lifecycle, analytics, "analytics", func(ctx context.Context) func() { return workers(ctx, analytics, analyticsJobs()...) })
		defer stopAnalytics()
		stopWorkers := electWorkers(lifecycle, control, "control", func(ctx context.Context) func() { return workers(ctx, control, operatorJobs()...) })
		defer stopWorkers()
	}
	// In split deployments the settlement process has no API and runs no
	// clock, upload or export jobs. Local standalone mode still uses a private pool.
	if mode == "settlement" || (mode == "" || mode == "worker") && os.Getenv("MANAGER_SEPARATE_SETTLEMENT") != "1" {
		cold, e := jobPool(lifecycle, db, 3)
		if e != nil {
			return e
		}
		defer cold.Close()
		stopCalculations := electWorkers(lifecycle, cold, "settlement", func(ctx context.Context) func() { return workers(ctx, cold, calculationJobs()...) })
		defer stopCalculations()
	}
	if !serve && !traderOnly {
		<-lifecycle.Done()
		return nil
	}
	auth := &sessions{db: db}
	web := ""
	if serve {
		web = "../web/dist"
		auth, err = newSessions(db, admin, viewer)
		if err != nil {
			return err
		}
		stopHeartbeat := workers(lifecycle, db, scheduledJob{"monitor", 30 * time.Second, 10 * time.Second, runMonitor})
		defer stopHeartbeat()
	}
	gin.SetMode(gin.ReleaseMode)
	desk := newTraderDesk(accounts{db})
	srv := http.Server{
		Addr:              "127.0.0.1:8080",
		Handler:           routerWithDesk(db, auth, web, desk),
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
	listener, err := net.Listen("tcp", srv.Addr)
	if err != nil {
		return err
	}
	defer listener.Close()
	var checks *pgxpool.Pool
	if traderOnly || split != "1" {
		checks, err = jobPool(lifecycle, db, 1)
		if err != nil {
			return err
		}
		defer checks.Close()
	}
	var stopMarks func()
	if traderOnly {
		var marks *pgxpool.Pool
		if os.Getenv("MANAGER_TRADER_MARKS") == "1" {
			marks, err = jobPool(lifecycle, db, markReaders)
			if err != nil {
				return err
			}
			defer marks.Close()
		}
		if err = desk.resume(ctx); err != nil {
			return err
		}
		if marks != nil {
			stopMarks = workers(lifecycle, marks, scheduledJob{"desk settlement", time.Second, 0, desk.watchMarks})
			defer stopMarks()
		}
	}
	if checks != nil {
		stopChecks := workers(lifecycle, checks, scheduledJob{"desk risk receipts", time.Second, 3 * time.Second, desk.flushRisk})
		defer func() {
			stopChecks()
			drain, done := context.WithTimeout(context.Background(), 3*time.Second)
			defer done()
			if e := desk.flushRisk(drain, checks); e != nil {
				log.Print("desk risk receipts pending")
			}
		}()
	}
	closed := make(chan error, 1)
	go func() {
		<-lifecycle.Done()
		drain, done := context.WithTimeout(context.Background(), 8*time.Second)
		defer done()
		closed <- srv.Shutdown(drain)
	}()
	log.Printf("offline manager listening at http://%s mode=%s", srv.Addr, mode)
	err = srv.Serve(listener)
	if errors.Is(err, http.ErrServerClosed) {
		if err = <-closed; err != nil {
			return err
		}
		if traderOnly {
			save, done := context.WithTimeout(context.Background(), 10*time.Second)
			defer done()
			if stopMarks != nil {
				stopMarks()
			}
			return desk.seal(save)
		}
		return nil
	}
	return err
}

func main() {
	if err := run(); err != nil {
		log.Fatal(err)
	}
}

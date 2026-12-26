package main

import (
	"context"
	_ "embed"
	"errors"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
)

//go:embed report.sql
var reportSchema string

type reportService struct{ db *pgxpool.Pool }

func registerReports(g *gin.RouterGroup, db *pgxpool.Pool) {
	r := g.Group("/reports", require("report.read"), require("accounts.read"))
	svc := reportService{db}
	r.GET("/options", svc.options)
	r.POST("/query", svc.query)
	r.GET("/plans", svc.plans)
	r.POST("/plans", svc.save)
	r.DELETE("/plans/:id", svc.remove)
	r.POST("/jobs", require("report.export"), svc.enqueue)
	r.GET("/jobs", require("report.export"), svc.jobs)
	r.GET("/jobs/:id/download", require("report.export"), svc.download)
}

func refreshReportHistory(ctx context.Context, db *pgxpool.Pool) error {
	return pgx.BeginTxFunc(ctx, db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		if _, err := tx.Exec(ctx, "REFRESH MATERIALIZED VIEW CONCURRENTLY manager_report_months"); err != nil {
			return err
		}
		_, err := tx.Exec(ctx, "UPDATE manager_report_sources SET prepared=version WHERE name='history'")
		return err
	})
}

type reportError string

func (e reportError) Error() string { return string(e) }

var errReportChanged = errors.New("report source or authorization changed")
var errReportLimit = errors.New("report quota reached")

func reportFail(c *gin.Context, err error) {
	var bad reportError
	var pg *pgconn.PgError
	errors.As(err, &pg)
	switch {
	case errors.As(err, &bad):
		fail(c, 400, bad.Error())
	case errors.Is(err, errScope):
		fail(c, 403, "没有此报表权限或已超出授权范围")
	case errors.Is(err, pgx.ErrNoRows):
		fail(c, 404, "未找到本人可访问的方案或任务")
	case errors.Is(err, errReportLimit):
		fail(c, 429, "报表任务已达限额，请稍后重试")
	case errors.Is(err, context.DeadlineExceeded) || pg != nil && pg.Code == "57014":
		fail(c, 408, "查询超时，请缩小统计范围")
	case pg != nil && pg.Code == "23505":
		fail(c, 409, "已存在同名查询方案")
	case errors.Is(err, errReportChanged) || pg != nil && (pg.Code == "40001" || pg.Code == "40P01"):
		fail(c, 409, "报表依据、权限或任务状态已变化，请刷新后重新查询")
	default:
		internal(c, err)
	}
}

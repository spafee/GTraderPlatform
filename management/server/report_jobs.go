package main

import (
	"errors"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type reportJob struct {
	ID         string      `json:"id"`
	Query      reportQuery `json:"query"`
	State      string      `json:"state"`
	CreatedAt  string      `json:"createdAt"`
	FinishedAt string      `json:"finishedAt"`
	ExpiresAt  string      `json:"expiresAt"`
	Rows       int         `json:"rows"`
	Error      string      `json:"error"`
}
type queuedReport struct {
	ID, Owner, Grants, Revision string
	Query                       reportQuery
	Source                      *performanceSource
}

const reportJobFields = `jsonb_build_object(
 'id',id::text,'state',CASE WHEN expires_at<=now() THEN 'expired' ELSE state END,
 'query',query-'_desk','createdAt',created_at,'finishedAt',coalesce(to_jsonb(finished_at),'""'::jsonb),
 'expiresAt',expires_at,'rows',row_count,'error',error)`

func (s reportService) enqueue(c *gin.Context) {
	var in struct {
		Query    reportQuery `json:"query"`
		Revision string      `json:"revision"`
	}
	if !readBody(c, &in) {
		return
	}
	s.queue(c, in.Query, in.Revision, nil)
}

func (s reportService) queue(c *gin.Context, q reportQuery, revision string, source *performanceSource) {
	if (q.Kind == performanceKind) != (source != nil) {
		fail(c, 400, "请从主子风险监控提交业绩导出")
		return
	}
	if revision == "" {
		fail(c, 400, "请先查询并核对报表版本")
		return
	}
	p, ctx := actor(c), c.Request.Context()
	k, err := q.exportKind(p)
	if err != nil {
		reportFail(c, err)
		return
	}
	var out reportJob
	err = pgx.BeginFunc(ctx, s.db, func(tx pgx.Tx) error {
		// Serialize only the short quota/admission transaction. Worker builds
		// and HTTP downloads never hold this application lock.
		if _, err := tx.Exec(ctx, "SELECT pg_advisory_xact_lock(197714,1)"); err != nil {
			return err
		}
		var mine, active, retained int
		if err := tx.QueryRow(ctx, `SELECT count(*) FILTER(WHERE state IN ('queued','running') AND owner_name=$1),
      count(*) FILTER(WHERE state IN ('queued','running')),count(*) FILTER(WHERE state IN ('queued','running','ready'))
      FROM manager_report_jobs WHERE expires_at>now()`, p.Username).Scan(&mine, &active, &retained); err != nil {
			return err
		}
		if mine >= 3 || active >= 16 || retained >= 64 {
			return errReportLimit
		}
		snap, err := exportStamp(ctx, tx, p, k, q, revision)
		if err != nil {
			return err
		}
		if revision != snap.revision {
			return errReportChanged
		}
		err = tx.QueryRow(ctx, `INSERT INTO manager_report_jobs(owner_name,query,grants,revision)
     VALUES($1,$2,$3,$4) RETURNING `+reportJobFields, p.Username, struct {
			reportQuery
			Source *performanceSource `json:"_desk,omitempty"`
		}{q, source}, snap.grants, snap.revision).Scan(&out)
		if err != nil {
			return err
		}
		return audit(ctx, tx, p.Username, "申请报表导出", out.ID, k.Label+" 全部分页", nil, out)
	})
	if err != nil {
		reportFail(c, err)
		return
	}
	c.JSON(200, out)
}

func (s reportService) jobs(c *gin.Context) {
	p, ctx := actor(c), c.Request.Context()
	items := []reportJob{}
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead, AccessMode: pgx.ReadOnly}, func(tx pgx.Tx) error {
		current, grants, err := reportPrincipal(ctx, tx, p.Username)
		if err != nil {
			return err
		}
		if !current.Can("report.export") {
			return errScope
		}
		rows, err := tx.Query(ctx, `SELECT `+reportJobFields+` FROM manager_report_jobs
      WHERE owner_name=$1 AND grants=$2 ORDER BY id DESC LIMIT 30`, current.Username, grants)
		if err != nil {
			return err
		}
		defer rows.Close()
		for rows.Next() {
			var item reportJob
			if err := rows.Scan(&item); err != nil {
				return err
			}
			if _, err := item.Query.exportKind(current); err == nil {
				items = append(items, item)
			}
		}
		return rows.Err()
	})
	if err != nil {
		reportFail(c, err)
		return
	}
	c.JSON(200, gin.H{"items": items})
}

func (s reportService) download(c *gin.Context) {
	p, ctx, id := actor(c), c.Request.Context(), c.Param("id")
	if !validFundID(id) {
		fail(c, 400, "报表任务编号无效")
		return
	}
	var file []byte
	err := pgx.BeginTxFunc(ctx, s.db, pgx.TxOptions{IsoLevel: pgx.RepeatableRead}, func(tx pgx.Tx) error {
		current, grants, err := reportPrincipal(ctx, tx, p.Username)
		if err != nil {
			return err
		}
		if !current.Can("report.export") {
			return errScope
		}
		var job reportJob
		err = tx.QueryRow(ctx, `SELECT `+reportJobFields+` FROM manager_report_jobs
      WHERE id=$1::text::bigint AND owner_name=$2 AND grants=$3`, id, current.Username, grants).Scan(&job)
		if err != nil {
			return err
		}
		if job.State != "ready" {
			return errReportChanged
		}
		if _, err = job.Query.exportKind(current); err != nil {
			return err
		}
		if err = checkReportFilter(ctx, tx, current, job.Query); err != nil {
			return err
		}
		err = tx.QueryRow(ctx, `SELECT file FROM manager_report_jobs WHERE id=$1::text::bigint AND owner_name=$2
     AND grants=$3 AND state='ready' AND expires_at>clock_timestamp()`, id, current.Username, grants).Scan(&file)
		if errors.Is(err, pgx.ErrNoRows) {
			return errReportChanged
		}
		if err != nil {
			return err
		}
		return audit(ctx, tx, current.Username, "下载报表", id, "下载本人已完成的离线报表", nil, job)
	})
	if err != nil {
		reportFail(c, err)
		return
	}
	c.Header("Content-Disposition", "attachment; filename=manager-report-"+id+".xlsx")
	c.Data(200, "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet", file)
}

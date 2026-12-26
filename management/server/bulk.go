package main

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"errors"
	"fmt"
	"maps"
	"net/http"
	"slices"
	"strings"
	"sync"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

type bulkService struct {
	db       *pgxpool.Pool
	mu       sync.Mutex
	previews map[string]bulkPreview
}

func registerBulk(r *gin.RouterGroup, db *pgxpool.Pool) {
	s := &bulkService{db: db, previews: make(map[string]bulkPreview)}
	// Template parameters are drafts and follow a separate publication workflow.
	group := r.Group("/ops/:kind", require("reference.read"), func(c *gin.Context) {
		kind := c.Param("kind")
		if _, ok := opsTables[kind]; !ok || kind == "parameter" {
			fail(c, 404, "该资料不提供批量处理或版本恢复")
		}
	})
	group.GET("/export", require("reference.export"), s.export)
	write := group.Group("", require("reference.write"))
	write.POST("/import/preview", s.importFile)
	write.POST("/import/apply", s.importFile)
	write.GET("/versions", s.versions)
	write.POST("/rollback/:id", s.restore)
}

func (s *bulkService) export(c *gin.Context) {
	kind := c.Param("kind")
	t := opsTables[kind]
	format := c.DefaultQuery("format", "xlsx")
	contentType := map[string]string{"csv": "text/csv; charset=utf-8", "xlsx": "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"}[format]
	if contentType == "" {
		fail(c, 400, "请选择 CSV 或 Excel 格式")
		return
	}
	q := strings.TrimSpace(c.Query("q"))
	filters := c.Request.URL.Query()
	from, args, err := t.from(q, filters)
	if err != nil || q != "" && !validText(q, 80) {
		fail(c, 400, "请检查筛选条件")
		return
	}
	ctx := c.Request.Context()
	sql := fmt.Sprintf("SELECT %s%s ORDER BY %s LIMIT %d", t.projection(), from, t.order, bulkMaxRows+1)
	rows, err := s.db.Query(ctx, sql, args...)
	if err != nil {
		internal(c, err)
		return
	}
	items, err := pgx.CollectRows(rows, pgx.RowToStructByPos[opsRecord])
	if err != nil {
		internal(c, err)
		return
	}
	if len(items) > bulkMaxRows {
		fail(c, 400, fmt.Sprintf("导出不能超过 %d 行，请缩小筛选范围", bulkMaxRows))
		return
	}
	file, err := bulkEncode(t, items, format)
	if err != nil {
		internal(c, err)
		return
	}
	if len(file) > bulkMaxBytes {
		fail(c, 400, "文件超过 2 MiB，请缩小筛选范围")
		return
	}
	search := map[string]string{"q": q}
	for _, key := range t.columns() {
		if value := filters.Get(key); value != "" {
			search[key] = value
		}
	}
	details := gin.H{"format": format, "count": len(items), "filter": search}
	if err := record(ctx, s.db, actor(c).Username, "导出"+t.label, t.label, "", details); err != nil {
		internal(c, err)
		return
	}
	c.Header("Content-Disposition", `attachment; filename="`+kind+"."+format+`"`)
	c.Data(http.StatusOK, contentType, file)
}

type bulkRequest struct {
	Format    string `json:"format"`
	Content   []byte `json:"content"`
	PreviewID string `json:"previewId"`
	Reason    string `json:"reason"`
}

type bulkPreview struct {
	id, format string
	digest     [32]byte
	expires    time.Time
}

// The service retains only a short-lived fingerprint per operator and catalog.
// Applying consumes the preview before taking locks, including on a stale version.
func (s *bulkService) remember(key string, in bulkRequest) string {
	next := bulkPreview{rand.Text(), in.Format, sha256.Sum256(in.Content), time.Now().Add(5 * time.Minute)}
	s.mu.Lock()
	defer s.mu.Unlock()
	for k, old := range s.previews {
		if !time.Now().Before(old.expires) {
			delete(s.previews, k)
		}
	}
	s.previews[key] = next
	return next.id
}

func (s *bulkService) consume(key string, in bulkRequest) bool {
	digest := sha256.Sum256(in.Content)
	s.mu.Lock()
	defer s.mu.Unlock()
	p, ok := s.previews[key]
	if !ok || p.id != in.PreviewID {
		return false
	}
	delete(s.previews, key)
	return time.Now().Before(p.expires) && p.digest == digest && p.format == in.Format
}

type bulkChange struct {
	Line   int        `json:"line"`
	Before *opsRecord `json:"before"`
	After  opsRecord  `json:"after"`
}

func (s *bulkService) importFile(c *gin.Context) {
	var in bulkRequest
	if !readBody(c, &in) {
		return
	}
	if len(in.Content) == 0 || len(in.Content) > bulkMaxBytes {
		fail(c, 400, "请选择不超过 2 MiB 的非空文件")
		return
	}
	kind := c.Param("kind")
	t := opsTables[kind]
	user := actor(c).Username
	key := user + "/" + kind
	apply := strings.HasSuffix(c.FullPath(), "/apply")
	reason := "导入预览"
	if apply {
		reason = strings.TrimSpace(in.Reason)
		if !validText(reason, 200) {
			fail(c, 400, "请填写 1 至 200 字的变更原因")
			return
		}
		if !s.consume(key, in) {
			fail(c, 409, "预览已失效或文件发生变化，请重新预览")
			return
		}
	}
	imported, err := bulkDecode(t, in.Format, in.Content, reason)
	if err != nil {
		fail(c, 400, err.Error())
		return
	}
	ctx := c.Request.Context()
	tx, err := s.db.Begin(ctx)
	if err != nil {
		internal(c, err)
		return
	}
	defer tx.Rollback(ctx)
	changes := make([]bulkChange, 0, len(imported))
	// Lock keys in the same order across competing uploads. Keep line
	// numbers from the original file for error reports and the review.
	order := make([]int, len(imported))
	for i := range order {
		order[i] = i
	}
	slices.SortFunc(order, func(a, b int) int {
		return strings.Compare(t.target(imported[a].Fields), t.target(imported[b].Fields))
	})
	for _, i := range order {
		ch := imported[i]
		prev, err := bulkCurrent(ctx, tx, t, ch)
		if err == nil && prev != nil && maps.Equal(prev.Fields, ch.Fields) {
			continue
		}
		var saved opsRecord
		if err == nil {
			saved, err = t.write(ctx, tx, user, ch)
		}
		if err != nil {
			status, message := opsError(err)
			fail(c, status, fmt.Sprintf("第 %d 行：%s", i+2, message))
			return
		}
		changes = append(changes, bulkChange{i + 2, prev, saved})
	}
	if !apply {
		// Exercise the real FK, validation and version checks without persisting
		// any simulated writes or their audit snapshots.
		if err := tx.Rollback(ctx); err != nil {
			internal(c, err)
			return
		}
		slices.SortFunc(changes, func(a, b bulkChange) int { return a.Line - b.Line })
		id := ""
		if len(changes) > 0 {
			id = s.remember(key, in)
		}
		c.JSON(200, gin.H{"previewId": id, "changes": changes, "total": len(imported)})
		return
	}
	details := gin.H{"format": in.Format, "count": len(changes), "unchanged": len(imported) - len(changes)}
	if err := audit(ctx, tx, user, "批量导入"+t.label, t.label, reason, nil, details); err != nil {
		internal(c, err)
		return
	}
	if err := tx.Commit(ctx); err != nil {
		internal(c, err)
		return
	}
	c.JSON(200, details)
}

func bulkCurrent(ctx context.Context, tx pgx.Tx, t opsTable, ch opsChange) (*opsRecord, error) {
	var where []string
	var args []any
	for i, key := range t.keys {
		where = append(where, fmt.Sprintf("%s=$%d", key, i+1))
		args = append(args, ch.Fields[key])
	}
	sql := "SELECT " + t.projection() + " FROM " + t.table + " WHERE " + strings.Join(where, " AND ") + " FOR UPDATE"
	var prev opsRecord
	err := tx.QueryRow(ctx, sql, args...).Scan(&prev.Fields, &prev.Version)
	if errors.Is(err, pgx.ErrNoRows) {
		if ch.Version == 0 {
			return nil, nil
		}
		return nil, errOpsStale
	}
	if err != nil {
		return nil, err
	}
	if prev.Version != ch.Version {
		return nil, errOpsStale
	}
	return &prev, nil
}

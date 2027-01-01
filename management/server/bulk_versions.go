package main

import (
	"errors"
	"maps"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// Project only business snapshots to reference editors. Full audit rows,
// including actors, terminal metadata and reasons, require separate permissions.
type bulkVersion struct {
	ID     string    `json:"id"`
	At     time.Time `json:"at"`
	Record opsRecord `json:"record"`
}

const bulkHistory = ` FROM manager_audit WHERE action=$1 AND target=$2 AND result='success' AND before_value IS NOT NULL`

func (s *bulkService) versions(c *gin.Context) {
	t := opsTables[c.Param("kind")]
	keys := make(map[string]string)
	for _, key := range t.keys {
		v := c.Query(key)
		if !validText(v, 80) || strings.Contains(v, " / ") {
			fail(c, 400, "请指定完整的业务键")
			return
		}
		keys[key] = v
	}
	size, offset, ok := pageParams(c)
	if !ok {
		return
	}
	ctx := c.Request.Context()
	const sql = `SELECT id::text,at,before_value` + bulkHistory + ` ORDER BY manager_audit.id DESC LIMIT $3 OFFSET $4`
	rows, err := s.db.Query(ctx, sql, "修改"+t.label, t.target(keys), size+1, offset)
	if err != nil {
		internal(c, err)
		return
	}
	items, err := pgx.CollectRows(rows, pgx.RowToStructByPos[bulkVersion])
	if err != nil {
		internal(c, err)
		return
	}
	more := len(items) > size
	if more {
		items = items[:size]
	}
	for i := range items {
		t.defaults(items[i].Record.Fields)
	}
	c.JSON(200, gin.H{"items": items, "more": more})
}

func (s *bulkService) restore(c *gin.Context) {
	t := opsTables[c.Param("kind")]
	id, err := strconv.ParseInt(c.Param("id"), 10, 64)
	if err != nil || id < 1 {
		fail(c, 400, "历史记录编号无效")
		return
	}
	var in opsChange
	if !readBody(c, &in) {
		return
	}
	if in.Version < 2 {
		fail(c, 400, "请指定当前版本")
		return
	}
	if message := t.validate(&in); message != "" {
		fail(c, 400, message)
		return
	}
	ctx := c.Request.Context()
	tx, err := s.db.Begin(ctx)
	if err != nil {
		internal(c, err)
		return
	}
	defer tx.Rollback(ctx)
	user := actor(c).Username
	target := t.target(in.Fields)
	var old opsRecord
	err = tx.QueryRow(ctx, "SELECT before_value"+bulkHistory+" AND id=$3", "修改"+t.label, target, id).Scan(&old)
	if errors.Is(err, pgx.ErrNoRows) {
		fail(c, 404, "未找到对应的历史版本")
		return
	}
	if err != nil {
		internal(c, err)
		return
	}
	t.defaults(old.Fields)
	if old.Version < 1 || old.Version >= in.Version || len(old.Fields) != len(t.columns()) || t.target(old.Fields) != target {
		fail(c, 409, "历史版本与当前资料不匹配，请刷新后核对")
		return
	}
	// The requested current version is a precondition, never a value to
	// resurrect. The server obtains the replacement fields from its audit.
	change := opsChange{opsRecord: opsRecord{Fields: old.Fields, Version: in.Version}, Reason: in.Reason}
	if message := t.validate(&change); message != "" {
		fail(c, 400, message)
		return
	}
	prev, err := bulkCurrent(ctx, tx, t, in)
	if err != nil {
		status, message := opsError(err)
		fail(c, status, message)
		return
	}
	if !maps.Equal(prev.Fields, in.Fields) || maps.Equal(prev.Fields, old.Fields) {
		fail(c, 409, "当前记录已变更或与恢复内容相同，请刷新后核对")
		return
	}
	saved, err := t.write(ctx, tx, user, change)
	if err != nil {
		status, message := opsError(err)
		fail(c, status, message)
		return
	}
	details := gin.H{"sourceVersion": old.Version, "version": saved.Version, "sourceAuditId": c.Param("id")}
	if err := audit(ctx, tx, user, "恢复版本"+t.label, target, in.Reason, nil, details); err != nil {
		internal(c, err)
		return
	}
	if err := tx.Commit(ctx); err != nil {
		internal(c, err)
		return
	}
	c.JSON(200, saved)
}

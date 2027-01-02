package main

import (
	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type accountNode struct {
	ID         string `json:"id"`
	Name       string `json:"name"`
	Level      string `json:"level"`
	Purpose    string `json:"purpose"`
	Status     string `json:"status"`
	Selectable bool   `json:"selectable"`
	Children   int    `json:"children"`
}

// Resolve both sides of the relationship inside the same scoped snapshot.
// A child with no visible parent is a root. Never expose its parent key,
// including through expansion by a guessed id or a search on the hidden name.
const visibleNodes = `WITH visible AS (
 SELECT id,name,level,purpose,status,parent_id,
 strpos(lower(id || ' ' || name),lower($12))>0 AS matched` + fromAccounts + `
 AND id<>$13 AND ($14 OR status<>'已销户')
)`

const rootNodes = visibleNodes + `
 SELECT a.id,a.name,a.level,a.purpose,a.status,a.matched,count(child.id)
 FROM visible a LEFT JOIN visible parent ON parent.id=a.parent_id
 LEFT JOIN visible child ON child.parent_id=a.id AND (a.matched OR child.matched)
 WHERE parent.id IS NULL
 GROUP BY a.id,a.name,a.level,a.purpose,a.status,a.matched
 HAVING a.matched OR count(child.id)>0
 ORDER BY a.id LIMIT $15 OFFSET $16`

const childNodes = visibleNodes + `
 SELECT a.id,a.name,a.level,a.purpose,a.status,true,0
 FROM visible a JOIN visible parent ON parent.id=a.parent_id
 WHERE parent.id=$17 AND (a.matched OR parent.matched)
 ORDER BY a.id LIMIT $15 OFFSET $16`

func (a accounts) accountTree(c *gin.Context) {
	if c.Query("portfolio") != "" {
		fail(c, 400, "仅支持内部账户")
		return
	}
	f, ok := parseFilter(c)
	if !ok {
		return
	}
	parent, exclude, closed := c.Query("parent"), c.Query("exclude"), c.DefaultQuery("includeClosed", "false")
	if parent != "" && !idPattern.MatchString(parent) || exclude != "" && !idPattern.MatchString(exclude) || closed != "true" && closed != "false" {
		fail(c, 400, "账户树筛选无效")
		return
	}
	term := f.Query
	f.Query = ""
	args := append(f.args(), term, exclude, closed == "true", f.size+1, f.offset)
	sql := rootNodes
	if parent != "" {
		sql = childNodes
		args = append(args, parent)
	}
	rows, err := a.db.Query(c.Request.Context(), sql, args...)
	if err != nil {
		internal(c, err)
		return
	}
	items, err := pgx.CollectRows(rows, pgx.RowToStructByPos[accountNode])
	if err != nil {
		internal(c, err)
		return
	}
	more := len(items) > f.size
	if more {
		items = items[:f.size]
	}
	c.JSON(200, gin.H{"items": items, "more": more})
}

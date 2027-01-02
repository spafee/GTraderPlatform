package main

import (
	"errors"
	"slices"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

type viewSettings struct {
	Columns []string `json:"columns"`
	Sort    string   `json:"sort"`
	Dir     string   `json:"dir"`
	Size    int      `json:"size"`
	Query   string   `json:"q"`
	Group   string   `json:"group"`
	Status  string   `json:"status"`
	Alert   bool     `json:"alert"`
}
type accountView struct {
	Version  int64         `json:"version"`
	Settings *viewSettings `json:"settings"`
}

func (v viewSettings) valid(page, source string) bool {
	if len(v.Columns) < 2 || len(v.Columns) > len(sortFields) || v.Columns[0] != "name" || v.Columns[1] != "id" || !slices.Contains(v.Columns, v.Sort) ||
		(v.Dir != "asc" && v.Dir != "desc") || (v.Size != 10 && v.Size != 20 && v.Size != 50) {
		return false
	}
	for i, col := range v.Columns {
		if sortFields[col] == "" || slices.Contains(v.Columns[:i], col) {
			return false
		}
	}
	return (v.Query == "" || validText(v.Query, 40) && (page != "stats" || source == "run")) &&
		(v.Group == "" || source == "management" && validGroup(v.Group)) &&
		(v.Status == "" || source == "management" && page == "accounts" && validStatus(v.Status)) &&
		(!v.Alert || page == "risk")
}

func (a accounts) viewSettings(c *gin.Context) {
	page, source := c.Query("view"), c.Query("source")
	if !slices.Contains([]string{"accounts", "risk", "stats"}, page) || source != "run" && source != "management" {
		fail(c, 400, "请核对表格和数据来源")
		return
	}
	if source == "run" && !nativeReader(c) {
		fail(c, 403, "无权访问已核账交易明细")
		return
	}
	p, ctx := actor(c), c.Request.Context()
	scope, err := fundDigest(p.AllAccounts, p.Groups, p.Accounts)
	if err != nil {
		internal(c, err)
		return
	}
	var in struct {
		accountView
		Reset bool `json:"reset"`
	}
	write := c.Request.Method == "PUT"
	if write {
		if !readBody(c, &in) {
			return
		}
		if in.Version < 0 || in.Reset != (in.Settings == nil) || in.Settings != nil && !in.Settings.valid(page, source) {
			fail(c, 400, "请保留名称、编号及排序列，并核对筛选条件")
			return
		}
	}
	var out accountView
	err = pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		var savedScope string
		err := tx.QueryRow(ctx, `SELECT version,settings,scope FROM manager_account_views
 WHERE owner_name=$1 AND page=$2 AND source=$3`, p.Username, page, source).Scan(&out.Version, &out.Settings, &savedScope)
		if err != nil && !errors.Is(err, pgx.ErrNoRows) {
			return err
		}
		if out.Settings != nil && (savedScope != scope || !out.Settings.valid(page, source)) {
			out.Settings = nil
		}
		if out.Settings != nil && out.Settings.Group != "" {
			if err = checkReportFilter(ctx, tx, p, reportQuery{Filters: map[string]string{"group": out.Settings.Group}}); errors.Is(err, errScope) {
				out.Settings = nil
			} else if err != nil {
				return err
			}
		}
		if !write {
			return nil
		}
		if out.Version != in.Version {
			return errVersion
		}
		if in.Settings != nil && in.Settings.Group != "" {
			if err = checkReportFilter(ctx, tx, p, reportQuery{Filters: map[string]string{"group": in.Settings.Group}}); err != nil {
				return err
			}
		}
		if in.Version == 0 {
			err = tx.QueryRow(ctx, `INSERT INTO manager_account_views(owner_name,page,source,scope,settings,version)
 VALUES($1,$2,$3,$4,$5,1) ON CONFLICT DO NOTHING RETURNING version`, p.Username, page, source, scope, in.Settings).Scan(&out.Version)
		} else {
			err = tx.QueryRow(ctx, `UPDATE manager_account_views SET scope=$4,settings=$5,version=version+1
 WHERE owner_name=$1 AND page=$2 AND source=$3 AND version=$6 RETURNING version`, p.Username, page, source, scope, in.Settings, in.Version).Scan(&out.Version)
		}
		if errors.Is(err, pgx.ErrNoRows) {
			return errVersion
		}
		if err != nil {
			return err
		}
		out.Settings = in.Settings
		return audit(ctx, tx, p.Username, "个人表格设置", page+"/"+source, "调整个人视图", gin.H{"version": in.Version}, gin.H{"version": out.Version, "reset": in.Reset})
	})
	switch {
	case errors.Is(err, errVersion):
		fail(c, 409, "表格设置已变化，请刷新后重试")
	case errors.Is(err, errScope):
		fail(c, 403, "账户组已超出当前范围")
	case err != nil:
		internal(c, err)
	default:
		c.Header("Cache-Control", "no-store")
		c.JSON(200, out)
	}
}

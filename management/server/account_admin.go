package main

import (
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
)

// Account administration works on the local simulation only.
func registerAccountAdmin(r *gin.RouterGroup, a accounts) {
	read := r.Group("", require("accounts.read"))
	read.GET("/account-directory", a.directory)
	read.GET("/accounts/:id/profile", a.profile)
	write := read.Group("", require("accounts.write"))
	write.POST("/accounts/batch", a.openBatch)
	write.PUT("/accounts/:id/bindings", a.saveBindings)
	write.POST("/accounts/:id/terminals", a.changeTerminal)
	write.POST("/accounts/:id/copy", a.copyDraft)
	manage := write.Group("", entireScope)
	manage.POST("/account-groups", a.saveGroup)
	manage.PUT("/account-groups", a.saveGroup)
	manage.POST("/account-templates", a.saveTemplate)
	manage.PUT("/account-templates", a.saveTemplate)
}

func (a accounts) openBatch(c *gin.Context) {
	var req struct {
		Template        string `json:"template"`
		TemplateVersion int64  `json:"templateVersion"`
		Items           []struct {
			ID     string `json:"id"`
			Name   string `json:"name"`
			Group  string `json:"group"`
			Parent string `json:"parent"`
		} `json:"items"`
		Reason string `json:"reason"`
	}
	if !readBody(c, &req) {
		return
	}
	req.Reason = strings.TrimSpace(req.Reason)
	if !validGroup(req.Template) || req.TemplateVersion < 1 || len(req.Items) < 1 || len(req.Items) > 100 || !validText(req.Reason, 200) {
		fail(c, 400, "请指定模板及版本、1–100 个开户项和操作原因")
		return
	}
	ctx := c.Request.Context()
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		t, err := loadTemplate(ctx, tx, req.Template, req.TemplateVersion, "FOR SHARE")
		if err != nil {
			return err
		}
		for _, item := range req.Items {
			in := accountInput{
				settings: settings{ID: item.ID, Name: item.Name, Group: item.Group, Status: t.Status, MarginRate: t.MarginRate,
					OpenRate: t.OpenRate, CloseRate: t.CloseRate, TodayRate: t.TodayRate},
				Reason: req.Reason, Level: t.Level, Purpose: t.Purpose, Type: t.Type, Parent: &item.Parent,
			}
			if !in.valid() {
				return accountError("请核对开户项中的编号、名称和账户组")
			}
			if _, err := saveAccount(ctx, tx, in, actor(c), false, &t); err != nil {
				return err
			}
		}
		return nil
	})
	accountResult(c, err, gin.H{"count": len(req.Items)})
}

func (a accounts) copyDraft(c *gin.Context) {
	var req struct {
		Source        string `json:"source"`
		SourceVersion int64  `json:"sourceVersion"`
		Version       int64  `json:"version"`
		Reason        string `json:"reason"`
	}
	if !readBody(c, &req) {
		return
	}
	id := c.Param("id")
	req.Reason = strings.TrimSpace(req.Reason)
	if !idPattern.MatchString(id) || !idPattern.MatchString(req.Source) || req.Source == id || req.SourceVersion < 1 || req.Version < 1 || !validText(req.Reason, 200) {
		fail(c, 400, "请选择不同的来源和目标账户，并核对版本及操作原因")
		return
	}
	ctx := c.Request.Context()
	user := actor(c)
	var saved account
	err := pgx.BeginFunc(ctx, a.db, func(tx pgx.Tx) error {
		// Stable row order prevents two opposite copies from deadlocking.
		first, second := id, req.Source
		v1, v2 := req.Version, req.SourceVersion
		if first > second {
			first, second = second, first
			v1, v2 = v2, v1
		}
		target, err := editableAccount(ctx, tx, user, first, v1)
		if err != nil {
			return err
		}
		source, err := editableAccount(ctx, tx, user, second, v2)
		if err != nil {
			return err
		}
		if target.ID != id {
			target, source = source, target
		}
		saved, err = scanAccount(tx.QueryRow(ctx, `UPDATE manager_accounts SET margin_rate=$2::text::numeric,
            open_rate=$3::text::numeric,close_rate=$4::text::numeric,today_rate=$5::text::numeric,version=version+1
            WHERE id=$1 RETURNING `+accountFields, id, source.MarginRate, source.OpenRate, source.CloseRate, source.TodayRate))
		if err != nil {
			return err
		}
		after := struct {
			accountConfig
			Source        string `json:"source"`
			SourceVersion int64  `json:"sourceVersion"`
		}{saved.accountConfig, source.ID, source.Version}
		return audit(ctx, tx, user.Username, "复制账户参数草稿", id, req.Reason, target.accountConfig, after)
	})
	saved.restrict(user)
	accountResult(c, err, saved)
}

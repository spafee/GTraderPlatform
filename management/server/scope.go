package main

import (
	"errors"
	"github.com/gin-gonic/gin"
	"slices"
)

var errScope = errors.New("outside account scope")

// SQL callers bind these three arguments before any user filters, including
// for aggregates. Access by account ID never grants access to other members.
const accountScopeSQL = "($1::boolean OR group_name=ANY($2::text[]) OR id=ANY($3::text[]))"

func (p principal) scopeArgs() []any {
	return []any{p.AllAccounts, p.Groups, p.Accounts}
}

func (p principal) includesAccount(id, group string) bool {
	return p.AllAccounts || slices.Contains(p.Groups, group) || slices.Contains(p.Accounts, id)
}

func (p principal) managesGroup(group string) bool {
	return p.AllAccounts || slices.Contains(p.Groups, group)
}

func entireScope(c *gin.Context) {
	if !actor(c).AllAccounts {
		fail(c, 403, "该操作需要全部账户的数据范围")
	}
}

func opsWrite(c *gin.Context) {
	if c.Param("kind") == "parameter" {
		require("system.write")(c)
		return
	}
	require("reference.write")(c)
}

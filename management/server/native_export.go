package main

import (
	"bytes"
	"encoding/csv"
	"github.com/gin-gonic/gin"
	"regexp"
	"strings"
)

var csvNumber = regexp.MustCompile(`^-[0-9]+([.][0-9]+)?$`)

// Regenerate from the same page cursor under the current session and checked cut.
// Never accept client-supplied rows as the contents of an audited download.
func (a accounts) exportBusiness(c *gin.Context, columns []string, items [][]*string, cut string) {
	var buf bytes.Buffer
	buf.WriteString("\uFEFF")
	w := csv.NewWriter(&buf)
	w.UseCRLF = true
	_ = w.Write(columns)
	for _, row := range items {
		cells := make([]string, len(row))
		for i, cell := range row {
			v := "不可用"
			if cell != nil && *cell != "" {
				v = *cell
				if strings.ContainsRune("=+@-\t\r\n＝＋－＠", []rune(v)[0]) && !csvNumber.MatchString(v) {
					v = "'" + v
				}
			}
			cells[i] = v
		}
		_ = w.Write(cells)
	}
	w.Flush()
	if w.Error() != nil {
		internal(c, w.Error())
		return
	}
	if err := record(c.Request.Context(), a.db, actor(c).Username, "导出明细", c.Query("page"), "交易系统分段记录", gin.H{"cut": cut, "after": c.Query("after"), "account": c.Query("account"), "term": c.Query("term"), "day": c.Query("day"), "count": len(items)}); err != nil {
		internal(c, err)
		return
	}
	c.Header("Content-Disposition", "attachment; filename=run-"+c.Query("page")+".csv")
	c.Data(200, "text/csv; charset=utf-8", buf.Bytes())
}

package main

import (
	"errors"
	"os"
	"time"

	"gtrader/manager/internal/uatorders"

	"github.com/gin-gonic/gin"
)

// The source is deployment configuration, never a client-supplied path or query.
func configuredUAT() (*uatorders.Batch, error) {
	dir, run := os.Getenv("MANAGER_UAT_DIR"), os.Getenv("MANAGER_UAT_RUN")
	source, vendor := os.Getenv("MANAGER_UAT_SOURCE"), os.Getenv("MANAGER_UAT_VENDOR")
	if dir == "" && run == "" && source == "" && vendor == "" {
		return nil, nil
	}
	return uatorders.NewBatch(dir, run, source, vendor)
}

func (a *sessions) uatOrders(c *gin.Context) {
	if a.uat == nil {
		fail(c, 404, "未启用 UAT 报撤核对")
		return
	}
	if c.Request.URL.RawQuery != "" || c.Request.ContentLength != 0 {
		fail(c, 400, "核对仅使用服务端指定批次，不接受查询参数或请求体")
		return
	}
	report, err := a.uat.Read()
	if err != nil {
		// Never send server paths or partial order data to the browser.
		var pathErr *os.PathError
		if errors.As(err, &pathErr) {
			fail(c, 409, "三方记录不可读取，请检查指定批次文件")
		} else {
			fail(c, 409, err.Error())
		}
		return
	}
	c.JSON(200, gin.H{
		"stage": report.Stage, "run": report.Run, "source": report.Source, "checkedAt": time.Now().UTC(),
		"signed": false, "readOnly": true, "orders": report.Orders,
	})
}

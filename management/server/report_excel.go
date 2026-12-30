package main

import (
	"archive/zip"
	"context"
	"fmt"
	"io"
	"strconv"
	"strings"

	"github.com/jackc/pgx/v5"
	"github.com/xuri/excelize/v2"
)

const maxReportRows = 200000
const maxReportBytes = 32 << 20

// excelize streams worksheet XML to temporary storage but packages the
// workbook into a final byte buffer. Enforce the compressed cap while writing.
type reportZipLimit struct {
	ctx  context.Context
	dst  io.Writer
	left int
}

func (w *reportZipLimit) Write(p []byte) (int, error) {
	if err := w.ctx.Err(); err != nil {
		return 0, err
	}
	if len(p) > w.left {
		return 0, reportError("文件超过 32 MiB，请缩小范围")
	}
	n, err := w.dst.Write(p)
	w.left -= n
	return n, err
}

func exportWorkbook(ctx context.Context, tx pgx.Tx, job queuedReport, k reportKind, st reportStatement) ([]byte, int, error) {
	book := excelize.NewFile()
	defer book.Close()
	book.SetZipWriter(func(w io.Writer) excelize.ZipWriter { return zip.NewWriter(&reportZipLimit{ctx, w, maxReportBytes}) })
	if err := book.SetSheetName("Sheet1", "统计结果"); err != nil {
		return nil, 0, err
	}
	stream, err := book.NewStreamWriter("统计结果")
	if err != nil {
		return nil, 0, err
	}
	if err := stream.SetColWidth(1, len(st.columns), 21); err != nil {
		return nil, 0, err
	}
	if err := stream.SetPanes(&excelize.Panes{Freeze: true, YSplit: 1, TopLeftCell: "A2", ActivePane: "bottomLeft"}); err != nil {
		return nil, 0, err
	}
	style, err := book.NewStyle(&excelize.Style{Font: &excelize.Font{Bold: true, Color: "FFFFFF"}, Fill: excelize.Fill{Type: "pattern", Color: []string{"165FB5"}, Pattern: 1}})
	if err != nil {
		return nil, 0, err
	}
	line := make([]any, len(st.columns))
	for i, c := range st.columns {
		title := c.Label
		if c.Unit != "" {
			title += "（" + c.Unit + "）"
		}
		line[i] = excelize.Cell{StyleID: style, Value: title}
	}
	if err := stream.SetRow("A1", line); err != nil {
		return nil, 0, err
	}
	rows, err := tx.Query(ctx, st.sql+fmt.Sprintf(" LIMIT %d", maxReportRows+1), st.args...)
	if err != nil {
		return nil, 0, err
	}
	defer rows.Close()
	inputBudget := 64 << 20
	n := 0
	for rows.Next() {
		if n >= maxReportRows {
			return nil, 0, reportError("报表超过 20 万行，请按日期或账户拆分")
		}
		values, err := scanReportRow(rows, len(st.columns))
		if err != nil {
			return nil, 0, err
		}
		// Use string cells, never formulas or float64. Identifiers, monetary
		// precision, and untrusted labels all survive Excel import intact.
		for i, v := range values {
			inputBudget -= len(v)
			if inputBudget < 0 {
				return nil, 0, reportError("单元格内容合计超过 64 MiB，请缩小查询范围")
			}
			if len(v) > 4096 {
				return nil, 0, reportError("单元格内容过长，请缩小统计范围")
			}
			line[i] = v
		}
		n++
		if err = stream.SetRow("A"+strconv.Itoa(n+1), line); err != nil {
			return nil, 0, err
		}
	}
	if err = rows.Err(); err != nil {
		return nil, 0, err
	}
	if err = stream.Flush(); err != nil {
		return nil, 0, err
	}
	if _, err = book.NewSheet("统计口径"); err != nil {
		return nil, 0, err
	}
	if err = book.SetColWidth("统计口径", "A", "A", 26); err != nil {
		return nil, 0, err
	}
	if err = book.SetColWidth("统计口径", "B", "B", 96); err != nil {
		return nil, 0, err
	}
	source := "管理端离线样本"
	if runtimeDay != "" {
		source = "管理端业务记录"
	}
	if runReportSource(k.Key) != "" {
		source = "交易系统已确认交易段"
	}
	notes := [][]any{{k.Label, k.Note}, {"数据源", source + "，空值表示不可用或不适用。金额与编号保留精确文本。"}, {"日期", job.Query.From + " 至 " + job.Query.To}, {"报表版本", job.Revision}, {"任务编号", job.ID}}
	granularity := map[string]string{"day": "日", "week": "周", "month": "月", "quarter": "季", "year": "年"}[job.Query.Period]
	labels := []string{}
	for _, key := range job.Query.Groups {
		col, _ := k.dimension(key)
		labels = append(labels, col.Label)
	}
	mode := "分组汇总"
	if job.Query.Detail {
		mode = "下钻明细"
	}
	notes = append(notes, []any{"统计周期", granularity}, []any{mode, strings.Join(labels, "、")})
	for _, d := range k.Dimensions {
		if v := job.Query.Filters[d.Key]; v != "" {
			notes = append(notes, []any{"筛选 · " + d.Label, v})
		}
	}
	for _, c := range k.Metrics {
		notes = append(notes, []any{c.Label, c.Note})
	}
	for i, row := range notes {
		if err = book.SetSheetRow("统计口径", "A"+strconv.Itoa(i+1), &row); err != nil {
			return nil, 0, err
		}
	}
	buffer, err := book.WriteToBuffer()
	if err != nil {
		return nil, 0, err
	}
	return buffer.Bytes(), n, nil
}

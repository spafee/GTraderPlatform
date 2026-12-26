package main

import (
	"bytes"
	"encoding/csv"
	"errors"
	"fmt"
	"io"
	"slices"
	"strconv"
	"strings"
	"unicode/utf8"

	"github.com/xuri/excelize/v2"
)

const (
	bulkMaxRows  = 1000
	bulkMaxBytes = 2 << 20
)

// Prefix spreadsheet expression markers and literal apostrophes. Undo exactly
// one such prefix on CSV re-import. XLSX always uses explicit string cells.
func bulkCSVPrefix(s string) bool {
	first, _ := utf8.DecodeRuneInString(s)
	return strings.ContainsRune("'=+-@＝＋－＠", first)
}

func bulkEncode(t opsTable, records []opsRecord, format string) ([]byte, error) {
	cols := t.columns()
	rows := [][]string{append(cols, "version")}
	for _, record := range records {
		row := make([]string, 0, len(cols)+1)
		for _, col := range cols {
			row = append(row, record.Fields[col])
		}
		rows = append(rows, append(row, strconv.Itoa(record.Version)))
	}
	if format == "csv" {
		var buf bytes.Buffer
		buf.WriteString("\uFEFF")
		writer := csv.NewWriter(&buf)
		writer.UseCRLF = true
		for _, row := range rows {
			for i, s := range row {
				if bulkCSVPrefix(s) {
					row[i] = "'" + s
				}
			}
		}
		if err := writer.WriteAll(rows); err != nil {
			return nil, err
		}
		return buf.Bytes(), nil
	}
	book := excelize.NewFile()
	defer book.Close()
	sheet := book.GetSheetName(0)
	last, _ := excelize.ColumnNumberToName(len(cols) + 1)
	if err := book.SetColWidth(sheet, "A", last, 22); err != nil {
		return nil, err
	}
	for i, row := range rows {
		for j, s := range row {
			cell, _ := excelize.CoordinatesToCellName(j+1, i+1)
			if err := book.SetCellStr(sheet, cell, s); err != nil {
				return nil, err
			}
		}
	}
	buf, err := book.WriteToBuffer()
	if err != nil {
		return nil, err
	}
	return buf.Bytes(), nil
}

func bulkDecode(t opsTable, format string, content []byte, reason string) ([]opsChange, error) {
	cols := t.columns()
	header := append(cols, "version")
	var rows [][]string
	var err error
	switch format {
	case "csv":
		rows, err = bulkCSV(content, len(header))
	case "xlsx":
		rows, err = bulkExcel(content, len(header))
	default:
		return nil, errors.New("请选择 CSV 或 Excel 格式")
	}
	if err != nil {
		return nil, err
	}
	if len(rows) == 0 || !slices.Equal(rows[0], header) {
		return nil, fmt.Errorf("首行列名及顺序应为 %s", strings.Join(header, ", "))
	}
	if len(rows) == 1 {
		return nil, errors.New("文件仅有表头，请填写资料后再导入")
	}
	seen := make(map[string]int)
	changes := make([]opsChange, 0, len(rows)-1)
	for i, row := range rows[1:] {
		text := strings.TrimSpace(row[len(cols)])
		version, err := strconv.Atoi(text)
		if err != nil || version < 0 || version > 2147483647 || strconv.Itoa(version) != text {
			return nil, fmt.Errorf("第 %d 行：新增记录版本请填 0，修改请保留原版本", i+2)
		}
		fields := make(map[string]string, len(cols))
		for j, col := range cols {
			fields[col] = row[j]
		}
		ch := opsChange{opsRecord: opsRecord{Fields: fields, Version: version}, Reason: reason}
		if message := t.validate(&ch); message != "" {
			return nil, fmt.Errorf("第 %d 行：%s", i+2, message)
		}
		key := t.target(fields)
		if first, ok := seen[key]; ok {
			return nil, fmt.Errorf("第 %d 行与第 %d 行的业务键重复", i+2, first)
		}
		seen[key] = i + 2
		changes = append(changes, ch)
	}
	return changes, nil
}

func bulkCSV(data []byte, width int) ([][]string, error) {
	if !utf8.Valid(data) {
		return nil, errors.New("CSV 文件请使用 UTF-8 编码")
	}
	r := csv.NewReader(bytes.NewReader(bytes.TrimPrefix(data, []byte("\uFEFF"))))
	r.FieldsPerRecord = width
	var rows [][]string
	previous := 0
	for {
		row, err := r.Read()
		if err == io.EOF {
			break
		}
		if err != nil {
			return nil, fmt.Errorf("第 %d 行：请检查 CSV 格式与列数", len(rows)+1)
		}
		line, _ := r.FieldPos(0)
		if line != previous+1 {
			return nil, fmt.Errorf("第 %d 行：请移除空行或换行", previous+1)
		}
		previous = line
		if len(rows) > bulkMaxRows {
			return nil, fmt.Errorf("每次最多导入 %d 行", bulkMaxRows)
		}
		for j, val := range row {
			if strings.HasPrefix(val, "'") && bulkCSVPrefix(val[1:]) {
				row[j] = val[1:]
			}
		}
		rows = append(rows, row)
	}
	return rows, nil
}

func bulkExcel(data []byte, width int) ([][]string, error) {
	invalid := errors.New("请检查 Excel 文件格式，使用单个工作表的 .xlsx 文件")
	book, err := excelize.OpenReader(bytes.NewReader(data), excelize.Options{
		RawCellValue: true, UnzipSizeLimit: 16 << 20, UnzipXMLSizeLimit: 8 << 20,
	})
	if err != nil {
		return nil, invalid
	}
	defer book.Close()
	sheets := book.GetSheetList()
	if len(sheets) != 1 {
		return nil, invalid
	}
	it, err := book.Rows(sheets[0])
	if err != nil {
		return nil, invalid
	}
	defer it.Close()
	var rows [][]string
	for it.Next() {
		if len(rows) > bulkMaxRows {
			return nil, fmt.Errorf("每次最多导入 %d 行", bulkMaxRows)
		}
		row, err := it.Columns(excelize.Options{RawCellValue: true})
		if err != nil || len(row) != width {
			return nil, fmt.Errorf("第 %d 行：请检查列数和版本", len(rows)+1)
		}
		for j := range row {
			cell, _ := excelize.CoordinatesToCellName(j+1, len(rows)+1)
			formula, err := book.GetCellFormula(sheets[0], cell)
			if err != nil || formula != "" {
				return nil, fmt.Errorf("单元格 %s 请粘贴值，不能使用公式", cell)
			}
		}
		rows = append(rows, row)
	}
	if it.Error() != nil {
		return nil, invalid
	}
	return rows, nil
}

// Command uat-orders compares three completed UAT snapshots without contacting any service.
package main

import (
	"bytes"
	_ "embed"
	"fmt"
	"html/template"
	"io"
	"os"

	"gtrader/manager/internal/uatorders"
)

//go:embed report.html
var page string

func main() {
	if err := run(os.Args[1:], os.Stdout); err != nil {
		fmt.Fprintln(os.Stderr, "核对失败：", err)
		os.Exit(1)
	}
}

func run(args []string, out io.Writer) error {
	if len(args) < 1 || len(args) > 2 || args[0] == "" {
		return fmt.Errorf("用法：uat-orders <目录> [预期批次]")
	}
	var expected string
	if len(args) == 2 {
		expected = args[1]
		if expected == "" {
			return fmt.Errorf("预期批次格式错误")
		}
	}
	result, err := uatorders.Offline(args[0], expected)
	if err != nil {
		return err
	}
	tmpl, err := template.New("report").Parse(page)
	if err != nil {
		return err
	}
	var buf bytes.Buffer
	if err := tmpl.Execute(&buf, result); err != nil {
		return err
	}
	_, err = buf.WriteTo(out)
	return err
}

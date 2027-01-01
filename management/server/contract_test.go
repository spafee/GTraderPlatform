package main

import (
	"encoding/json"
	"os"
	"regexp"
	"slices"
	"strings"
	"testing"

	"github.com/gin-gonic/gin"
)

// Bind published operations to actual Gin routes, including parameterized
// imports, receipts and downloads. Remove dead docs as part of route changes.
func TestHTTPContract(t *testing.T) {
	gin.SetMode(gin.TestMode)
	var names []string
	variable := regexp.MustCompile(`:([A-Za-z0-9_]+)`)
	for _, profile := range []string{"demo", "runtime"} {
		t.Setenv("MANAGER_DATA_PROFILE", profile)
		for _, r := range router(nil, &sessions{}, "").Routes() {
			names = append(names, r.Method+" "+variable.ReplaceAllString(r.Path, "{$1}"))
		}
	}
	slices.Sort(names)
	names = slices.Compact(names)
	raw, err := os.ReadFile("../contracts/openapi.json")
	if err != nil {
		t.Fatal(err)
	}
	var document struct {
		Servers []struct{ URL string }
		Paths   map[string]map[string]struct {
			OperationID string
			Tags        []string
			Summary     string
			Responses   map[string]any
		}
	}
	if err = json.Unmarshal(raw, &document); err != nil {
		t.Fatal(err)
	}
	if len(document.Servers) != 1 || document.Servers[0].URL != "/api" {
		t.Fatal("OpenAPI base path")
	}
	seen := map[string]bool{}
	var documented []string
	for path, verbs := range document.Paths {
		for verb, op := range verbs {
			if seen[op.OperationID] || op.OperationID == "" || op.Summary == "" || len(op.Responses) == 0 {
				t.Fatal("invalid OpenAPI operation", verb, path)
			}
			seen[op.OperationID] = true
			documented = append(documented, strings.ToUpper(verb)+" "+document.Servers[0].URL+path)
		}
	}
	slices.Sort(documented)
	if !slices.Equal(names, documented) {
		t.Fatalf("actual %v, contract %v", names, documented)
	}
}

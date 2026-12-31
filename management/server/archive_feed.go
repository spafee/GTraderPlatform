package main

import (
	"net/url"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"

	"github.com/gin-gonic/gin"
	"gtrader/manager/internal/archivefeed"
)

func configuredFeeds() (map[string]*archivefeed.Source, error) {
	spec := os.Getenv("MANAGER_ARCHIVE_FEEDS")
	if spec == "" {
		return nil, nil
	}
	mode, err := profile()
	if err != nil || mode != "runtime" {
		return nil, archivefeed.ErrInvalid
	}
	valid := regexp.MustCompile(`^[a-zA-Z0-9][a-zA-Z0-9._-]{0,62}$`)
	sources := map[string]*archivefeed.Source{}
	seen := map[string]bool{}
	for _, entry := range strings.Split(spec, ",") {
		host, dir, ok := strings.Cut(entry, "=")
		_, duplicate := sources[host]
		if !ok || !valid.MatchString(host) || duplicate || seen[dir] || !filepath.IsAbs(dir) || filepath.Clean(dir) != dir {
			return nil, archivefeed.ErrInvalid
		}
		// An unreadable observation source must not prevent management login
		// or expose another host. Keep that label unavailable until a rebind.
		source, _ := archivefeed.Open(dir)
		seen[dir] = true
		sources[host] = source
	}
	return sources, nil
}

func (a *sessions) archiveEvents(c *gin.Context) {
	if len(a.feeds) == 0 {
		fail(c, 404, "未启用逐笔观测")
		return
	}
	q, err := url.ParseQuery(c.Request.URL.RawQuery)
	host := q.Get("host")
	source, known := a.feeds[host]
	before := int64(0)
	if err == nil && q.Has("before") {
		before, err = strconv.ParseInt(q.Get("before"), 10, 64)
	}
	if err != nil || before < 0 || len(q["host"]) != 1 || len(q["before"]) > 1 || len(q) != 1+len(q["before"]) || !known || c.Request.ContentLength != 0 {
		fail(c, 400, "无效的来源或序号")
		return
	}
	if source == nil {
		fail(c, 409, "观测源不可用，请检查指定批次")
		return
	}
	page, err := source.Read(before)
	if err != nil {
		fail(c, 409, "观测中断或记录校验失败，请核对原始归档")
		return
	}
	c.JSON(200, gin.H{"host": host, "page": page})
}
func (a *sessions) feedNames() []string {
	hosts := make([]string, 0, len(a.feeds))
	for name := range a.feeds {
		hosts = append(hosts, name)
	}
	slices.Sort(hosts)
	return hosts
}

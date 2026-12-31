package main

import (
	"os"
	"strings"
	"testing"
)

func TestArchivePermissions(t *testing.T) {
	t.Setenv("MANAGER_DATA_PROFILE", "runtime")
	t.Setenv("MANAGER_ARCHIVE_FEEDS", "")
	db := profileDB(t)
	client := clientFixture{t: t, r: testRouter(t, db)}
	path := "monitor/archive-events?host=source"
	client.call("GET", path, "", 401)
	client.signIn("viewer")
	client.call("GET", path, "", 403)
	client.signIn("admin")
	client.call("GET", path, "", 404)
	if strings.Contains(client.call("GET", "me", "", 200).Body.String(), "archiveHosts") {
		t.Fatal("disabled source exposed")
	}
	t.Setenv("MANAGER_ARCHIVE_FEEDS", "source="+t.TempDir()+"/missing")
	client = clientFixture{t: t, r: testRouter(t, db)}
	client.signIn("admin")
	client.call("GET", path, "", 409)
	client.call("GET", path+"&dir=other", "", 400)
	if dir := os.Getenv("MANAGER_TEST_FEED"); dir != "" {
		t.Setenv("MANAGER_ARCHIVE_FEEDS", "source="+dir)
		client = clientFixture{t: t, r: testRouter(t, db)}
		client.signIn("viewer")
		client.call("GET", path, "", 403)
		client.signIn("admin")
		for _, suffix := range []string{"&host=x", "&dir=x", "&before=-1", "&before=1&before=2"} {
			client.call("GET", path+suffix, "", 400)
		}
		client.call("GET", path+"&before=9223372036854775807", "", 409)
		if !strings.Contains(client.call("GET", path, "", 200).Body.String(), "ordinal") {
			t.Fatal("no events")
		}
	}
}

func TestSettledBatchAccess(t *testing.T) {
	t.Setenv("MANAGER_DATA_PROFILE", "runtime")
	t.Setenv("MANAGER_BATCH_ROOT", t.TempDir())
	t.Setenv("MANAGER_ARCHIVE_FEEDS", "source="+t.TempDir())
	client := clientFixture{t: t, r: testRouter(t, profileDB(t))}
	const url = "monitor/settled-batch?host=source"
	client.call("GET", url, "", 401)
	client.signIn("viewer")
	client.call("GET", url, "", 403)
	client.signIn("admin")
	for _, bad := range []string{"&host=other", "&run=x", "&dir=other", "-unknown"} {
		client.call("GET", url+bad, "", 400)
	}
	client.call("GET", url, "", 409)
	if !strings.Contains(client.call("GET", "me", "", 200).Body.String(), "autoSettlement") {
		t.Fatal("missing feature")
	}
}

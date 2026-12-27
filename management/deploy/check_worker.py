"""Exercise an ephemeral local Compose project with its synthetic CI data."""

import io
import json
import os
import time
import zipfile
from http.cookiejar import CookieJar
from urllib.request import HTTPCookieProcessor, ProxyHandler, Request, build_opener


def main():
    base = f"http://127.0.0.1:{int(os.environ['MANAGER_PORT'])}/api/"
    http = build_opener(ProxyHandler({}), HTTPCookieProcessor(CookieJar()))

    def request(path, data=None):
        req = Request(base + path)
        if data is not None:
            req.add_header("Content-Type", "application/json")
            req.add_header("X-GTrader-Request", "1")
            req.data = json.dumps(data).encode()
        with http.open(req, timeout=10) as response:
            if path.endswith("/download"):
                return response.read()
            return json.load(response)

    request("login", {"username": "admin", "password": os.environ["MANAGER_ADMIN_PASSWORD"]})
    try:
        query = {
            "kind": "daily", "period": "day", "groups": ["period", "account", "currency"],
            "from": "2026-12-24", "to": "2026-12-25",
        }
        report = request("reports/query", {"query": query})
        if report["total"] < 1:
            raise RuntimeError("missing report samples")
        job = request("reports/jobs", {"query": query, "revision": report["revision"]})
        for _ in range(30):
            current = next(row for row in request("reports/jobs")["items"] if row["id"] == job["id"])
            if current["state"] == "failed":
                raise RuntimeError("report generation failed")
            if current["state"] == "ready":
                if current["rows"] != report["total"]:
                    raise RuntimeError("worker row count differs")
                data = request("reports/jobs/" + job["id"] + "/download")
                with zipfile.ZipFile(io.BytesIO(data)) as workbook:
                    if workbook.testzip() or "xl/worksheets/sheet1.xml" not in workbook.namelist():
                        raise RuntimeError("invalid Excel archive")
                print("Compose worker delivered", current["rows"], "rows")
                return
            time.sleep(1)
        raise RuntimeError("worker deadline exceeded")
    finally:
        request("logout", {})


if __name__ == "__main__":
    main()

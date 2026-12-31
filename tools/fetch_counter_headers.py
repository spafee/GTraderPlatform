#!/usr/bin/env python3
"""Fetch six data headers and one CTP client declaration for an isolated, offline Release build.

Run as sdk=$(python3 tools/fetch_counter_headers.py "$RUNNER_TEMP").
The only stdout line is the fresh directory containing ctp/ and tap/.
Do not cache or upload this directory. Upstream notices are at
https://github.com/vnpy/vnpy_ctp/blob/bdb50ded4b124820207f89d8318cdbc516eedbed/LICENSE
https://github.com/vnpy/vnpy_tap/blob/c05ccfeedcc293befe85ffaafdf39d9e499650a7/LICENSE
"""
from hashlib import sha256
from pathlib import Path
import argparse
import subprocess
import sys
import tempfile


HEADERS = {
    # vnpy_ctp tag 6.7.11.6. The published vendor data differs from 6.7.10.
    ("ctp", "bdb50ded4b124820207f89d8318cdbc516eedbed"): {
        "ThostFtdcTraderApi.h": "82d59955ff6ae9e9d590e3a2b30ca44c5b66beeb93ee8cc3783835a5df6535a4",
        "ThostFtdcUserApiDataType.h": "0e83c85a4e1a6660f707f82666d565cb026c1c0971c31f0c78676b8b28bcb4e4",
        "ThostFtdcUserApiStruct.h": "9efebd2f0d52f38582fbcfdb17be811c4e1c79c49cf55668d6d5208bb7a4cc52",
    },
    ("tap", "c05ccfeedcc293befe85ffaafdf39d9e499650a7"): {
        "TapAPICommDef.h": "28d2dfeec4bcbe68ddf6a034a1723cb179e5125925681023fc68baf60ace06b9",
        "TapQuoteAPIDataType.h": "3098872243bcfbb1d3c4153f51fe76c4001091c1daf2629b7f3782c3bb183a16",
        "iTapAPICommDef.h": "b3fb947b29b7417ea76fb023f5d2669331996d5e8c95ced194c7f86ae0142bf2",
        "iTapTradeAPIDataType.h": "b2e2ca37b969ead3fa2e726cddfd20304a789490344ae7fa54ebd02ae09fc203",
    },
}


def fetch(parent: Path, *, client: bool = False) -> Path:
    directory = Path(tempfile.mkdtemp(prefix="counter-headers-", dir=parent.resolve(strict=True)))
    for (name, commit), files in HEADERS.items():
        if client:
            if name != "ctp":
                continue
            files = {**files, "ThostFtdcMdApi.h":
                     "d86f42f19f79bf6566e03c005a0467907932eecb9d790e7b6dc56ce5c85be6f6"}
        repo = "vnpy_" + name
        dest = directory / name
        dest.mkdir()
        for filename, digest in files.items():
            url = f"https://raw.githubusercontent.com/vnpy/{repo}/{commit}/{repo}/api/include/{name}/{filename}"
            data = subprocess.check_output([
                "curl", "-q", "--fail", "--silent", "--show-error", "--proto", "=https",
                "--connect-timeout", "10", "--max-time", "45", "--retry", "2",
                "--max-filesize", "1048576", url,
            ])
            if sha256(data).hexdigest() != digest:
                raise SystemExit(f"Invalid SHA256 for {repo}@{commit} {filename}")
            (dest / filename).write_bytes(data)
            print(f"{repo}@{commit} {filename} SHA256 {digest}", file=sys.stderr)
    return directory


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("--ctp-client", action="store_true", help="only the CTP Trader and MD headers")
    args = parser.parse_args()
    print(fetch(args.parent, client=args.ctp_client))

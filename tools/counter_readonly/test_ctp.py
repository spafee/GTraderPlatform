"""Generate a CTP mock from the local 6.7.13 headers. Link no vendor library."""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent


def mock(headers, market):
    name = "Md" if market else "Trader"
    api = f"CThostFtdc{name}Api"
    text = (headers / f"ThostFtdc{name}Api.h").read_text("ascii", errors="replace")
    methods = re.findall(r"^\s*virtual\s+(.+?)\s*=\s*0\s*;", text, re.MULTILINE)
    bodies = {
        "RegisterFront": 'assert(std::string(pszFrontAddress)=="tcp://example.invalid:1234");',
        "RegisterSpi": "spi=pSpi;",
        "Init": "spi->OnFrontConnected();",
        "Release": "assert(!spi);",
        "ReqAuthenticate": """
            CThostFtdcRspAuthenticateField data{};
            strcpy(data.UserID,"fixture");
            strcpy(data.BrokerID,"0001");
            spi->OnRspAuthenticate(&data,nullptr,mode=="bad_auth_id" ? 0 : nRequestID,true);
            return 0;
        """,
        "ReqUserLogin": """
            assert(!sent && std::string(pReqUserLoginField->Password)=="private_fixture");
            sent=true;
            CThostFtdcRspInfoField info{};
            CThostFtdcRspUserLoginField data{};
            if (mode=="error") info.ErrorID=88;
            if (mode!="anonymous") {
              strcpy(data.UserID,mode=="conflict" ? "other" : "fixture");
              strcpy(data.BrokerID,"0001");
            }
            const int id=mode=="bad_id" ? 93 : mode=="implicit" ? 0 : nRequestID;
            spi->OnRspUserLogin(&data,&info,id,mode!="nonfinal");
            return 0;
        """,
        "ReqQryTradingAccount": """
            CThostFtdcTradingAccountField data{};
            strcpy(data.AccountID,mode=="wrong_account" ? "other" : "fixture");
            strcpy(data.BrokerID,"0001");
            spi->OnRspQryTradingAccount(&data,nullptr,nRequestID,true);
            return 0;
        """,
        "ReqQryInvestorPosition": """
            CThostFtdcInvestorPositionField data{};
            strcpy(data.InvestorID,"fixture");
            strcpy(data.BrokerID,"0001");
            if (mode!="empty") spi->OnRspQryInvestorPosition(&data,nullptr,nRequestID,false);
            spi->OnRspQryInvestorPosition(nullptr,nullptr,nRequestID,true);
            return 0;
        """,
    }
    parts = [f"struct {name}Mock final : {api} {{ CThostFtdc{name}Spi* spi=nullptr; bool sent=false;"]
    for signature in methods:
        key = signature.split("(")[0].split()[-1]
        parts.append(signature + " override { " + bodies.get(key, "std::abort();") + " }")
    signature = "const char*,bool,bool,bool" if market else "const char*,bool"
    parts += ["};", f"{api}* {api}::CreateFtdc{name}Api({signature}) {{static {name}Mock m; return &m;}}"]
    return "\n".join(parts)


def run(temp, trade, quote):
    body = """
#include <cassert>
#include <string>
#include <cstdlib>
#include <cstring>
#include <ThostFtdcTraderApi.h>
#include <ThostFtdcMdApi.h>
const std::string mode=std::getenv("CTP_CASE");
"""
    (temp / "mock.cpp").write_text(body + mock(trade, False) + "\n" + mock(quote, True))
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-pthread",
                    "-isystem", trade, "-isystem", quote, HERE / "ctp.cpp",
                    "mock.cpp", "-o", "probe"], cwd=temp, check=True)

    def test(market, mode, expected, rc):
        name = "md" if market else "trade"
        args = ["simulation-" + name, "evaluation", "tcp://example.invalid:1234",
                "0001", "fixture", "private_fixture", "test"]
        if not market:
            args += ["app_fixture", "auth_fixture"]
        if mode == "input":
            args[4] = "x" * 13
        p = subprocess.run(["/bin/sh", "-c", "exec ./probe 3>&1 1>&2"], cwd=temp,
                           env={**os.environ, "CTP_CASE": mode}, text=True,
                           input="\n".join(args) + "\n", capture_output=True, timeout=5)
        text = "".join(f"ctp_{name}={k} code={v} rows={n}\n" for k, v, n in expected)
        if p.returncode != rc or p.stderr or p.stdout != text:
            raise AssertionError(f"{name} {mode} unexpected exit or output")

    connect = [("connect", 0, 1)]
    auth = connect + [("auth", 0, 1)]
    login = [("login", 0, 1)]
    passed = [("passed", 0, 0)]
    for market in (False, True):
        start = connect if market else auth
        test(market, "input", [], 2)
        for mode, code in (("error", 88), ("conflict", -3), ("bad_id", -2), ("nonfinal", -6)):
            test(market, mode, start + [("login", code, 0)], 1)
    test(True, "implicit", connect + [("implicit_login_id", 0, 0)] + login + passed, 0)
    test(True, "anonymous", connect + login + passed, 0)
    test(False, "implicit", auth + [("login", -2, 0)], 1)
    test(False, "anonymous", auth + [("login", -3, 0)], 1)
    test(False, "bad_auth_id", connect + [("auth", -2, 0)], 1)
    test(False, "wrong_account", auth + login + [("funds", -3, 0)], 1)
    for mode, rows in (("ok", 1), ("empty", 0)):
        test(False, mode, auth + login + [("funds", 0, 1), ("positions", 0, rows)] + passed, 0)
    print("CTP offline callbacks passed")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("usage: test_ctp.py TRADER_INCLUDE MD_INCLUDE")
    with tempfile.TemporaryDirectory() as directory:
        run(Path(directory), Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())

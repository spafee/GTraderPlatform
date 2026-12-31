"""Offline TAP probes. Pass the Linux trade and quote SDK include directories."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
INPUT = "test.invalid\n12345\n" + "x" * 512 + "\nuser_fixture\nprivate_fixture\n"


def mock(headers, trade, overrides=None):
    # Derive unused pure virtual methods from the supplied interface. Never
    # link a vendor library. An unexpected call (including any write) aborts.
    api = "ITapTradeAPI" if trade else "ITapQuoteAPI"
    factory = "ITapTradeAPI" if trade else "TapQuoteAPI"
    header = "iTapTradeAPI.h" if trade else "TapQuoteAPI.h"
    source = (headers / header).read_text("ascii", errors="replace")
    interface = re.split(rf"class\s+{api}\s*\{{", source, maxsplit=1)[1]
    methods = re.findall(r"^\s*virtual\s+(.+?)\s*=\s*0\s*;", interface, re.MULTILINE)
    # Deliver the callbacks before writing the session ID, as permitted for
    # a synchronous response. Return a distinct funding account and user.
    bodies = {
        "SetAPINotify": "spi=pSpi;" if trade else "spi=apiNotify;",
        "SetHostAddress": 'assert(std::string(IP)=="test.invalid" && port==12345);',
        "Disconnect": "spi->OnDisconnect(1);",
        "Login": """
            assert(!logged && loginAuth->ISModifyPassword=='N');
            logged=true;
            assert(std::string(loginAuth->Password)=="private_fixture");
            LoginInfo info{};
            strcpy(info.UserNo,mode=="wrong_user" ? "other" : loginAuth->UserNo);
            if (mode=="login_error") spi->OnRspLogin(-67,nullptr);
            else spi->OnRspLogin(0,&info);
            if (mode=="duplicate") spi->OnRspLogin(0,&info);
        """ + ("""
            if (mode=="challenge") spi->OnRtnContactInfo(0,'Y',"private_contact");
            else spi->OnAPIReady(0);
            if (mode=="reconnect") spi->OnConnect("test.invalid");
            if (mode=="twice") spi->OnAPIReady(0);
        """ if trade else 'spi->OnAPIReady(); if (mode=="twice") spi->OnAPIReady();'),
    }
    if trade:
        bodies["Login"] = 'if (mode=="license") {spi->OnRspLogin(10004,nullptr); return 0;}\n' + bodies["Login"]
        bodies["QryAccount"] = """
            TapAPIAccountInfo row{};
            strcpy(row.AccountNo,"account_fixture");
            if (mode=="multiple") spi->OnRspQryAccount(11,0,'N',&row);
            spi->OnRspQryAccount(11,0,'Y',mode=="empty" ? nullptr : &row);
            *sessionID=11;
        """
        bodies["QryFund"] = """
            if (mode=="unavailable") { *sessionID=12; spi->OnRspQryFund(12,0,'Y',nullptr); return 0; }
            assert(std::string(qryReq->AccountNo)=="account_fixture");
            TapAPIFundData row{};
            strcpy(row.AccountNo,mode=="wrong_account" ? "other" : qryReq->AccountNo);
            spi->OnRtnFund(&row);
            spi->OnRspQryFund(12,0,'N',&row);
            spi->OnRspQryFund(mode=="mixed" ? 90 : 12,0,'Y',&row);
            *sessionID=mode=="session" ? 91 : 12;
        """
        bodies["QryPosition"] = """
            assert(std::string(qryReq->AccountNo)=="account_fixture");
            spi->OnRspQryPosition(13,0,'Y',nullptr);
            *sessionID=13;
        """
    else:
        bodies["QryCommodity"] = """
            if (mode=="unavailable") { *sessionID=12; spi->OnRspQryCommodity(12,0,'Y',nullptr); return 0; }
            TapAPIQuoteCommodityInfo row{};
            auto& key=row.Commodity;
            strcpy(key.ExchangeNo,"CME");
            key.CommodityType=TAPI_COMMODITY_TYPE_FUTURES;
            strcpy(key.CommodityNo,"ES");
            if (mode=="zero_row") row={};
            if (mode=="no_exchange") key.ExchangeNo[0]=0;
            if (mode=="blank_exchange") strcpy(key.ExchangeNo,"  ");
            if (mode=="long_exchange") memset(key.ExchangeNo,'A',sizeof(key.ExchangeNo));
            if (mode=="no_product") key.CommodityNo[0]=0;
            if (mode=="control") key.CommodityNo[1]=31;
            if (mode=="long_product") memset(key.CommodityNo,'B',sizeof(key.CommodityNo));
            if (mode=="none") key.CommodityType=TAPI_COMMODITY_TYPE_NONE;
            if (mode=="unknown") key.CommodityType='?';
            spi->OnRspQryCommodity(12,0,'N',&row);
            if (mode=="empty_end") { *sessionID=12; spi->OnRspQryCommodity(12,0,'Y',nullptr); return 0; }
            key.CommodityType=TAPI_COMMODITY_TYPE_OPTION;
            if (mode=="invalid_last") row={};
            spi->OnRspQryCommodity(mode=="mixed" ? 90 : 12,0,'Y',&row);
            *sessionID=mode=="session" ? 91 : 12;
        """
    bodies.update(overrides or {})
    parts = ["#include <cassert>\n#include <cstdlib>\n#include <cstring>\n#include <string>",
             f"#include <{header}>",
             "using namespace ITapTrade; using LoginInfo=TapAPITradeLoginRspInfo;"
             if trade else "using LoginInfo=TapAPIQuotLoginRspInfo;",
             f"struct Mock final : {api} {{ {api}Notify* spi=nullptr;",
             'bool logged=false; std::string mode=std::getenv("TAP_CASE");']
    for signature in methods:
        name = re.search(r"(\w+)\s*\(", signature)[1]
        body = bodies.get(name, "std::abort();")
        parts.append(f"{signature} override {{ {body} return 0; }}")
    parts += ["};", f'extern "C" {api}* Create{factory}(const TapAPIApplicationInfo* app,TAPIINT32& code) {{',
              "assert(std::strlen(app->AuthCode)==512);",
              "assert(!app->ReConnectCount && !app->ReConnectSeconds && app->LogLevel==APILOGLEVEL_NONE);"
              if trade else "assert(app->IsLogEncryption==APIYNFLAG_YES);",
              "code=0; return new Mock; }",
              f'extern "C" void Free{factory}({api}* p) {{ delete static_cast<Mock*>(p); }}']
    if not trade:
        parts += ['extern "C" TAPIINT32 SetTapQuoteAPIDataPath(const TAPICHAR*) {return 0;}',
                  'extern "C" TAPIINT32 SetTapQuoteAPILogLevel(TAPILOGLEVEL x) {return x!=APILOGLEVEL_NONE;}']
    return "\n".join(parts)


def check(directory, headers, trade):
    name = "tap_trade" if trade else "tap_quote"
    (directory / "mock.cpp").write_text(mock(headers, trade))
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-pthread", "-isystem", headers,
                    HERE / (name + ".cpp"), "mock.cpp", "-o", "probe"], cwd=directory, check=True)

    def run(mode, expected, data=INPUT):
        # Exact output prevents disclosure of any fields on any descriptor.
        p = subprocess.run(["/bin/sh", "-c", "exec ./probe 3>&1 1>&2"], cwd=directory,
                           env={**os.environ, "TAP_CASE": mode}, text=True, input=data,
                           capture_output=True, timeout=5)
        lines = "".join(f"{name}={stage} code={code} rows={rows}\n" for stage, code, rows in expected)
        rc = {"ok": 0, "empty_end": 0, "input": 2}.get(mode, 1)
        if p.returncode != rc or p.stderr or p.stdout != lines:
            raise AssertionError(f"{name} {mode} unexpected exit or output")

    ready = [("login", 0, 0), ("ready", 0, 0)]
    queried = ready + ([("accounts", 0, 1)] if trade else [])
    rows = [("funds", 0, 2), ("positions", 0, 0)] if trade else [("commodities", 0, 2)]
    run("ok", queried + rows + [("passed", 0, 0)])
    run("login_error", [("login", -67, 0)])
    run("wrong_user", [("login_mismatch", -1, 0)])
    run("mixed", queried + [("invalid_reply", -1, 0)])
    run("session", queried + [("session_mismatch", -1, 0)])
    run("twice", [("login", 0, 0), ("unexpected_ready", -1, 0)])
    run("duplicate", [("login", 0, 0), ("duplicate_login" if trade else "login_mismatch", -1, 0)])
    run("unavailable", queried + [("no_funds" if trade else "no_commodities", -1, 0)])
    if trade:
        run("reconnect", [("login", 0, 0), ("reconnect", -1, 0)])
        run("license", [("user_not_authorized", 10004, 0)])
        run("wrong_account", queried + [("account_mismatch", -1, 0)])
        run("multiple", ready + [("ambiguous_account", -1, 0)])
        run("empty", ready + [("no_account", -1, 0)])
        run("challenge", [("login", 0, 0), ("second_auth_required", 0, 0)])
    else:
        run("empty_end", ready + [("commodities", 0, 1), ("passed", 0, 0)])
        for bad in ("zero_row", "no_exchange", "blank_exchange", "long_exchange",
                    "no_product", "control", "long_product", "none", "unknown", "invalid_last"):
            run(bad, ready + [("invalid_reply", -1, 0)])
    for old, new in [("12345", "0"), ("12345", "65536"), ("12345", "123q"),
                     ("user_fixture", "u" * 21), ("private_fixture", "a\0b"),
                     ("private_fixture", ""), ("xx\n", "xxx\n"), ("xx\n", "x\n")]:
        run("input", [("input", -1, 0)], INPUT.replace(old, new))
    print(name, "offline callbacks passed")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("usage: test_tap.py TRADE_INCLUDE QUOTE_INCLUDE")
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(tmp), Path(sys.argv[1]).resolve(), True)
        check(Path(tmp), Path(sys.argv[2]).resolve(), False)

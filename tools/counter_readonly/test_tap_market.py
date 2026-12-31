"""Offline TAP market callbacks using just the quote SDK's data and interface headers."""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

from test_tap import INPUT, mock

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]

# All callbacks run before the request returns its session ID. Login leaves
# TradeDate empty. The feed supplies neither TradingState nor CurrencyNo.
MARKET = {
    "QryCommodity": r"""
        assert(logged);
        TapAPIQuoteCommodityInfo row{};
        strcpy(row.Commodity.ExchangeNo,"NYMEX");
        row.Commodity.CommodityType=TAPI_COMMODITY_TYPE_FUTURES;
        strcpy(row.Commodity.CommodityNo,"CL");
        row.CommodityTickSize=mode=="no_tick" ? 0 : 0.01;
        row.ContractSize=1000;
        spi->OnRspQryCommodity(11,0,'Y',&row);
        *sessionID=mode=="commodity_session" ? 91 : 11;
    """,
    "QryContract": r"""
        TapAPIQuoteContractInfo row{};
        auto& c=row.Contract;
        strcpy(c.Commodity.ExchangeNo,"NYMEX");
        c.Commodity.CommodityType=TAPI_COMMODITY_TYPE_FUTURES;
        strcpy(c.Commodity.CommodityNo,"CL");
        c.CallOrPutFlag1=c.CallOrPutFlag2=TAPI_CALLPUT_FLAG_NONE;
        row.ContractType='1';
        strcpy(c.ContractNo1,"2701");
        spi->OnRspQryContract(12,0,'N',&row);
        strcpy(c.ContractNo1,mode=="no_contract" ? "2703" : "2702");
        if (mode=="wrong_venue") strcpy(c.Commodity.ExchangeNo,"OTHER");
        if (mode=="ambiguous") spi->OnRspQryContract(12,0,'N',&row);
        spi->OnRspQryContract(mode=="mixed" ? 92 : 12,0,'Y',&row);
        *sessionID=mode=="contract_session" ? 92 : 12;
    """,
    "SubscribeQuote": r"""
        assert(contract && std::string(contract->Commodity.ExchangeNo)=="NYMEX");
        assert(contract->Commodity.CommodityType==TAPI_COMMODITY_TYPE_FUTURES);
        assert(std::string(contract->Commodity.CommodityNo)=="CL");
        assert(std::string(contract->ContractNo1)=="2702");
        TapAPIQuoteWhole q{};
        q.Contract=*contract;
        q.QBidPrice[0]=72.25;
        q.QAskPrice[0]=72.26;
        q.QBidQty[0]=15;
        q.QAskQty[0]=6;
        strcpy(q.DateTimeStamp,"2026-12-29 17:42:00.123");
        if (mode=="push_before_ack") spi->OnRtnQuote(&q);
        auto ack=q;
        if (mode=="empty_snapshot") {
            ack.QBidPrice[0]=ack.QAskPrice[0]=0;
            ack.QBidQty[0]=ack.QAskQty[0]=0;
        }
        if (mode=="bad_ack_time") strcpy(ack.DateTimeStamp,"2026-12-29 17:62:00.123");
        if (mode=="wrong_ack") strcpy(ack.Contract.ContractNo1,"2704");
        spi->OnRspSubscribeQuote(13,mode=="ack_error" ? -4 : 0,'Y',
                                 mode=="ack_error" ? nullptr : &ack);
        strcpy(q.DateTimeStamp,"2026-12-29 17:42:00.124");
        if (mode=="wrong_push") strcpy(q.Contract.ContractNo1,"2701");
        spi->OnRtnQuote(&q);
        if (mode=="disconnect") spi->OnDisconnect(77);
        auto bad=q;
        strcpy(bad.DateTimeStamp,"2026-12-29 17:42:00.125");
        if (mode=="bad_time") strcpy(bad.DateTimeStamp,"2026-12-29 17:62:00.125");
        else if (mode=="off_grid") bad.QBidPrice[0]=72.255;
        else if (mode=="one_sided") bad.QBidQty[0]=0;
        else {
            bad.QBidPrice[0]=bad.QAskPrice[0]=0;
            bad.QBidQty[0]=bad.QAskQty[0]=0;
            bad.QLastPrice=72.26;
        }
        spi->OnRtnQuote(&bad);
        strcpy(q.DateTimeStamp,"2026-12-29 17:42:00.126");
        ++q.QBidQty[0];
        spi->OnRtnQuote(&q);
        if (mode=="unsolicited_cancel") spi->OnRspUnSubscribeQuote(14,0,'Y',contract);
        if (mode=="late_disconnect") spi->OnDisconnect(77);
        *sessionID=mode=="subscription_session" ? 93 : 13;
        if (mode=="send_error") return -5;
    """,
}


def run(temp, headers):
    (temp / "mock.cpp").write_text(mock(headers, False, MARKET))
    includes = [ROOT / "schemas/include", ROOT / "runtime/include"]
    includes.extend(ROOT / "applications" / name / "include"
                    for name in ("ems", "execution_projection", "strategy_sim"))
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-pthread",
                    "-isystem", headers, *[f"-I{path}" for path in includes],
                    HERE / "tap_market.cpp", "mock.cpp", "-o", "probe"],
                   cwd=temp, check=True)

    def test(mode, expected):
        flag = "" if mode == "no_flag" else "--simulation"
        proc = subprocess.run(["/bin/sh", "-c", f"exec ./probe {flag} NYMEX CL 2702 3>&1 1>&2"],
                              cwd=temp, env={**os.environ, "TAP_CASE": mode},
                              text=True, input=INPUT, capture_output=True, timeout=10)
        assert proc.returncode == expected and not proc.stderr, mode
        rows = {}
        for line in proc.stdout.splitlines():
            m = re.fullmatch(r"tap_quote=([a-z_]+) code=(-?[0-9]+) rows=([0-9]+)", line)
            assert m and m[1] not in rows, mode
            rows[m[1]] = int(m[2]), int(m[3])
        if not expected:
            required = dict(day_known=0, subscriptions=1, valid_snapshots=int(mode!="empty_snapshot"),
                            empty_snapshot=int(mode=="empty_snapshot"), pushes=3,
                            accepted=2, state_missing=2, rejected=1, cleared=1, passed=0)
            reason = {"bad_time": "time", "one_sided": "quantity"}.get(mode, mode)
            if mode=="empty_snapshot":
                reason="empty_book"
            for outcome in ("time", "empty_book", "price", "quantity", "spread", "off_grid"):
                required[outcome] = int(reason == outcome)
            assert all(rows.get(k) == (0, n) for k, n in required.items()), mode
            assert list(rows)[-1] == "passed" and not any(code for code, _ in rows.values()), mode
        elif expected == 1:
            assert "passed" not in rows and any(code for code, _ in rows.values()), mode
            if mode in ("subscription_session", "send_error"):
                assert rows.get("accepted", (0,0))[1] == 0 and rows.get("subscriptions", (0,0))[1] == 0
            if mode in ("disconnect", "late_disconnect", "unsolicited_cancel"):
                assert rows["cleared"] == (0, 1), mode
        else:
            assert not rows, mode

    test("no_flag", 2)
    for mode in ("empty_book", "bad_time", "off_grid", "one_sided", "empty_snapshot"):
        test(mode, 0)
    for mode in ("bad_ack_time", "wrong_user", "login_error", "duplicate", "twice", "no_tick",
                 "no_contract", "wrong_venue", "ambiguous", "mixed", "commodity_session",
                 "contract_session", "subscription_session", "wrong_ack", "ack_error",
                 "wrong_push", "push_before_ack", "disconnect", "late_disconnect",
                 "unsolicited_cancel", "send_error"):
        test(mode, 1)
    print("TAP read-only unified market callbacks passed")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: test_tap_market.py QUOTE_INCLUDE")
    with tempfile.TemporaryDirectory() as directory:
        run(Path(directory), Path(sys.argv[1]).resolve())

"""Link the read-only market driver to synchronous CTP 6.7.13 callbacks only."""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
MOCK = r"""
#include <ThostFtdcMdApi.h>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <string_view>

const std::string_view mode=std::getenv("MD_CASE");
struct Feed final : CThostFtdcMdApi {
  CThostFtdcMdSpi* spi{};
  bool login{},sent{};

  int ReqUserLogin(CThostFtdcReqUserLoginField* req,int id) override {
    assert(!login && id>0 && std::string_view(req->Password)=="fixture_only");
    login=true;
    CThostFtdcRspInfoField info{};
    CThostFtdcRspUserLoginField response{};
    if (mode!="implicit" && mode!="foreign_blank" && mode!="bound_blank") {
      std::strcpy(response.UserID,mode=="wrong_user" ? "other" : "test");
      std::strcpy(response.BrokerID,mode=="wrong_broker" ? "7777" : "9999");
    }
    std::strcpy(response.TradingDay,mode=="bad_day" ? "20260230" : "20260105");
    if (mode=="login_error") info.ErrorID=71;
    spi->OnRspUserLogin(&response,&info,mode=="bad_id" ? id+1 : mode=="implicit" ? 0 : id,
                        mode!="nonfinal");
    if (mode=="reconnect") spi->OnFrontConnected();
    return 0;
  }

  int SubscribeMarketData(char* ids[],int count) override {
    assert(login && !sent && count==2 && std::string_view(ids[0])=="rb2705" &&
           std::string_view(ids[1])==(mode=="silver" ? "ag2704" : "cu2702"));
    sent=true;
    CThostFtdcRspInfoField info{};
    for (int i=0;i<2;++i) {
      CThostFtdcSpecificInstrumentField ack{};
      std::strcpy(ack.InstrumentID,mode=="unknown_ack" ? "zz2707" :
                  mode=="duplicate_ack" ? ids[0] : ids[i]);
      if (mode=="ack_error") info.ErrorID=88;
      if (mode!="no_ack")
        spi->OnRspSubMarketData(mode=="null_ack" ? nullptr : &ack,&info,0,i==1);
      if (mode=="unsolicited_cancel") spi->OnRspUnSubMarketData(&ack,&info,0,true);
    }
    for (int round=0;round<2;++round) {
      for (int k=0;k<2;++k) {
        CThostFtdcDepthMarketDataField tick{};
        std::strcpy(tick.InstrumentID,mode=="unknown_tick" ? "zz2707" : ids[k]);
        std::strcpy(tick.TradingDay,"20260105");
        std::strcpy(tick.ActionDay,"20260105");
        std::strcpy(tick.UpdateTime,"09:32:12");
        tick.UpdateMillisec=round*10;
        if (mode!="implicit" && mode!="foreign_blank" && mode!="bound_blank") std::strcpy(tick.ExchangeID,"SHFE");
        tick.BidPrice1=k ? (mode=="silver" ? 8201 : 79800) : 3586;
        tick.AskPrice1=tick.BidPrice1+(k && mode!="silver" ? 10 : 1);
        tick.BidVolume1=5+round;
        tick.AskVolume1=3;
        if (mode=="disconnect" && k==1 && round) spi->OnFrontDisconnected(99);
        if (round==1 && k==0 && (mode=="exchange_change" || mode=="day_change" || mode=="no_exchange")) {
          auto bad=tick;
          if (mode=="exchange_change") std::strcpy(bad.ExchangeID,"DCE");
          if (mode=="day_change") std::strcpy(bad.TradingDay,"20260106");
          if (mode=="no_exchange") std::memset(bad.ExchangeID,0,sizeof(bad.ExchangeID));
          spi->OnRtnDepthMarketData(&bad);
        }
        if (mode=="recover" && k==1 && round) {
          auto bad=tick;
          bad.AskPrice1+=1;
          spi->OnRtnDepthMarketData(&bad);
          ++tick.UpdateMillisec;
        }
        spi->OnRtnDepthMarketData(&tick);
      }
    }
    if (mode=="logged_out") spi->OnRspUserLogout(nullptr,&info,0,true);
    if (mode=="late_error") spi->OnRspError(&info,0,true);
    return mode=="send_error" ? -7 : 0;
  }
  void Init() override { spi->OnFrontConnected(); }
  void Release() override { assert(!spi); }
  void RegisterFront(char* front) override {
    assert(std::string_view(front)=="tcp://example.invalid:1234");
  }
  void RegisterSpi(CThostFtdcMdSpi* cb) override { spi=cb; }
  int Join() override { std::abort(); }
  const char* GetTradingDay() override { std::abort(); }
  void RegisterNameServer(char*) override { std::abort(); }
  void RegisterFensUserInfo(CThostFtdcFensUserInfoField*) override { std::abort(); }
  int UnSubscribeMarketData(char**,int) override { std::abort(); }
  int SubscribeForQuoteRsp(char**,int) override { std::abort(); }
  int UnSubscribeForQuoteRsp(char**,int) override { std::abort(); }
  int ReqUserLogout(CThostFtdcUserLogoutField*,int) override { std::abort(); }
  int ReqQryMulticastInstrument(CThostFtdcQryMulticastInstrumentField*,int) override { std::abort(); }
};
CThostFtdcMdApi* CThostFtdcMdApi::CreateFtdcMdApi(const char*,bool,bool,bool) {
  static Feed instance;
  return &instance;
}
"""


def run(temp, headers):
    (temp / "mock.cpp").write_text(MOCK)
    includes = [ROOT / "schemas/include", ROOT / "runtime/include"]
    includes.extend(ROOT / "applications" / item / "include"
                    for item in ["ems", "execution_projection", "strategy_sim"])
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-pthread",
                    "-isystem", headers, *[f"-I{inc}" for inc in includes],
                    HERE / "ctp_market.cpp", "mock.cpp", "-o", "probe"],
                   cwd=temp, check=True)

    def test(mode, rc):
        args = ["tcp://example.invalid:1234", "9999", "test", "fixture_only",
                "product", "rb2705", "cu2702"]
        if mode == "optional":
            args[4] = ""
        if mode in ("foreign_blank", "bound_blank"):
            args[1] = "8888"
        if mode == "duplicate":
            args[-1] = args[-2]
        if mode == "silver":
            args[-1] = "ag2704"
        if mode == "input":
            args[-1] = "cu2713"
        switch = "" if mode == "no_flag" else "--simulation"
        if mode in ("bound_blank", "implicit", "wrong_user", "wrong_broker"):
            switch += " --bound-md"
        p = subprocess.run(["/bin/sh", "-c", f"exec ./probe {switch} 3>&1 1>&2"],
                           cwd=temp, env={**os.environ, "MD_CASE": mode},
                           text=True, input="\n".join(args) + "\n",
                           capture_output=True, timeout=10)
        assert p.returncode == rc and not p.stderr, mode
        rows = {}
        for line in p.stdout.splitlines():
            m = re.fullmatch(r"ctp_md=([a-z_]+) code=(-?\d+) rows=(\d+)", line)
            assert m and m[1] not in rows, mode
            rows[m[1]] = int(m[2]), int(m[3])
        if not rc:
            if mode in ("bound_blank", "implicit"):
                assert rows.pop("identity_absent") == (0, 1)
            rejected = int(mode == "recover")
            assert rows == {k: (0, n) for k, n in dict(
                connect=1, login=1, subscriptions=2, pushes=4+rejected,
                accepted=4, rejected=rejected, first_valid=2, second_valid=2,
                time=0, empty_book=0, price=0, quantity=0, spread=0, off_grid=rejected,
                cleared=2, passed=0).items()}, mode
        elif rc == 1:
            assert "passed" not in rows and any(code for code, _ in rows.values()), mode
            if mode == "disconnect":
                assert rows["cleared"] == (0, 2) and rows["accepted"] == (0, 3)
        else:
            assert not rows

    for mode in ("input", "duplicate", "no_flag"):
        test(mode, 2)
    for mode in ("silver", "ok", "implicit", "recover", "optional", "bound_blank"):
        test(mode, 0)
    for mode in ("no_exchange", "exchange_change", "day_change", "wrong_user", "wrong_broker", "foreign_blank", "bad_day", "bad_id", "nonfinal",
                 "login_error", "ack_error", "duplicate_ack", "unknown_ack",
                 "unknown_tick", "disconnect", "late_error", "send_error",
                 "no_ack", "null_ack", "reconnect", "logged_out", "unsolicited_cancel"):
        test(mode, 1)
    print("CTP read-only unified market callbacks passed")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: test_ctp_market.py MD_INCLUDE")
    with tempfile.TemporaryDirectory() as directory:
        run(Path(directory), Path(sys.argv[1]).resolve())

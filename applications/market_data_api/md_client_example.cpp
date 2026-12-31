// Standalone C++17 CTP client. Only the original SDK header is required.
#include <ThostFtdcMdApi.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cfloat>
#include <chrono>
#include <cstring>
#include <future>
#include <iostream>

namespace {
struct Client final : CThostFtdcMdSpi {
  CThostFtdcMdApi* api = CThostFtdcMdApi::CreateFtdcMdApi();
  std::promise<void> done;
  int ticks{}, volume{};
  bool subscribed{};

  void OnFrontConnected() override {
    CThostFtdcReqUserLoginField login{};
    std::strcpy(login.BrokerID,"9999");
    std::strcpy(login.UserID,"10");
    assert(api->ReqUserLogin(&login,1) == 0);
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* r, CThostFtdcRspInfoField* e,
                      int id, bool last) override {
    assert(id == 1 && last && r && !e->ErrorID);
    assert(std::strcmp(r->TradingDay,api->GetTradingDay()) == 0);
    char symbol[] = "TEST99";
    char* ids[]{symbol};
    assert(api->SubscribeMarketData(ids,1) == 0);
  }
  void OnRspSubMarketData(CThostFtdcSpecificInstrumentField* r, CThostFtdcRspInfoField* e,
                          int, bool last) override {
    assert(last && !e->ErrorID && !std::strcmp(r->InstrumentID,"TEST99"));
    subscribed = true;
  }
  void OnRtnDepthMarketData(CThostFtdcDepthMarketDataField* r) override {
    assert(subscribed && !std::strcmp(r->InstrumentID,"TEST99"));
    assert(!std::strcmp(r->ExchangeID,"SIM") && r->SettlementPrice == DBL_MAX);
    assert(r->BidPrice5 < r->BidPrice1 && r->BidPrice1 < r->AskPrice1 && r->AskPrice1 < r->AskPrice5);
    assert(r->Volume > volume && r->AveragePrice == r->Turnover/r->Volume);
    volume = r->Volume;
    std::cout << r->InstrumentID << " " << r->UpdateTime << "." << r->UpdateMillisec
              << " last=" << r->LastPrice << " volume=" << r->Volume
              << " bid=" << r->BidPrice1 << " ask=" << r->AskPrice1 << '\n';
    if (++ticks == 2) {
      char* ids[]{r->InstrumentID};
      assert(api->UnSubscribeMarketData(ids,1) == 0);
    }
  }
  void OnRspUnSubMarketData(CThostFtdcSpecificInstrumentField*, CThostFtdcRspInfoField* e,
                            int, bool last) override {
    assert(!e->ErrorID && last && ticks == 2);
    subscribed = false;
    CThostFtdcUserLogoutField logout{};
    std::strcpy(logout.BrokerID,"9999");
    std::strcpy(logout.UserID,"10");
    assert(api->ReqUserLogout(&logout,2) == 0);
  }
  void OnRspUserLogout(CThostFtdcUserLogoutField*, CThostFtdcRspInfoField* e,
                       int id, bool last) override {
    assert(id == 2 && last && !e->ErrorID && !*api->GetTradingDay());
    done.set_value();
  }
};
}
int main() {
  Client client;
  auto completed = client.done.get_future();
  char front[] = "sim://offline";
  client.api->RegisterSpi(&client);
  client.api->RegisterFront(front);
  client.api->Init();
  assert(completed.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
  client.api->RegisterSpi(nullptr);
  client.api->Release();
}

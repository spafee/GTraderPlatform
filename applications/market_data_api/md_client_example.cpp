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
struct CMdSpi final : CThostFtdcMdSpi {
  CThostFtdcMdApi* pMdApi = CThostFtdcMdApi::CreateFtdcMdApi();
  std::promise<void> done;
  int ticks{}, volume{};
  bool subscribed{};

  void OnFrontConnected() override {
    CThostFtdcReqUserLoginField reqUserLogin{};
    std::strcpy(reqUserLogin.BrokerID, "9999");
    std::strcpy(reqUserLogin.UserID, "10");
    assert(pMdApi->ReqUserLogin(&reqUserLogin, 1) == 0);
  }

  void OnRspUserLogin(CThostFtdcRspUserLoginField* pRspUserLogin, CThostFtdcRspInfoField* pRspInfo,
                      int nRequestID, bool bIsLast) override {
    assert(nRequestID == 1 && bIsLast && pRspUserLogin && (!pRspInfo || !pRspInfo->ErrorID));
    assert(std::strcmp(pRspUserLogin->TradingDay, pMdApi->GetTradingDay()) == 0);
    TThostFtdcInstrumentIDType InstrumentID = "TEST99";
    char* ppInstrumentID[] = {InstrumentID};
    assert(pMdApi->SubscribeMarketData(ppInstrumentID, 1) == 0);
  }

  void OnRspSubMarketData(CThostFtdcSpecificInstrumentField* pSpecificInstrument,
                          CThostFtdcRspInfoField* pRspInfo, int nRequestID, bool bIsLast) override {
    assert(nRequestID > 0 && bIsLast && (!pRspInfo || !pRspInfo->ErrorID));
    assert(pSpecificInstrument && !std::strcmp(pSpecificInstrument->InstrumentID, "TEST99"));
    subscribed = true;
  }

  void OnRtnDepthMarketData(CThostFtdcDepthMarketDataField* pDepthMarketData) override {
    assert(subscribed && pDepthMarketData);
    const auto& depth = *pDepthMarketData;
    assert(!std::strcmp(depth.InstrumentID, "TEST99") && !std::strcmp(depth.ExchangeID, "SIM"));
    assert(depth.SettlementPrice == DBL_MAX);
    assert(depth.BidPrice5 < depth.BidPrice1 && depth.BidPrice1 < depth.AskPrice1 &&
           depth.AskPrice1 < depth.AskPrice5);
    assert(depth.Volume > volume && depth.AveragePrice == depth.Turnover / depth.Volume);
    volume = depth.Volume;
    std::cout << "InstrumentID=" << depth.InstrumentID << " UpdateTime=" << depth.UpdateTime
              << " UpdateMillisec=" << depth.UpdateMillisec << " LastPrice=" << depth.LastPrice
              << " Volume=" << depth.Volume << " BidPrice1=" << depth.BidPrice1
              << " AskPrice1=" << depth.AskPrice1 << '\n';
    if (++ticks == 2) {
      char* ppInstrumentID[] = {pDepthMarketData->InstrumentID};
      assert(pMdApi->UnSubscribeMarketData(ppInstrumentID, 1) == 0);
    }
  }

  void OnRspUnSubMarketData(CThostFtdcSpecificInstrumentField* pSpecificInstrument,
                            CThostFtdcRspInfoField* pRspInfo, int nRequestID, bool bIsLast) override {
    assert(nRequestID > 0 && bIsLast && (!pRspInfo || !pRspInfo->ErrorID) && ticks == 2);
    assert(pSpecificInstrument && !std::strcmp(pSpecificInstrument->InstrumentID, "TEST99"));
    subscribed = false;
    CThostFtdcUserLogoutField userLogout{};
    std::strcpy(userLogout.BrokerID, "9999");
    std::strcpy(userLogout.UserID, "10");
    assert(pMdApi->ReqUserLogout(&userLogout, 2) == 0);
  }

  void OnRspUserLogout(CThostFtdcUserLogoutField* pUserLogout, CThostFtdcRspInfoField* pRspInfo,
                       int nRequestID, bool bIsLast) override {
    assert(nRequestID == 2 && bIsLast && (!pRspInfo || !pRspInfo->ErrorID));
    assert(pUserLogout && !std::strcmp(pUserLogout->UserID, "10") && !*pMdApi->GetTradingDay());
    done.set_value();
  }
};
}
int main() {
  CMdSpi mdSpi;
  auto completed = mdSpi.done.get_future();
  char pszFrontAddress[] = "sim://offline";
  mdSpi.pMdApi->RegisterSpi(&mdSpi);
  mdSpi.pMdApi->RegisterFront(pszFrontAddress);
  mdSpi.pMdApi->Init();
  assert(completed.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
  mdSpi.pMdApi->RegisterSpi(nullptr);
  mdSpi.pMdApi->Release();
}

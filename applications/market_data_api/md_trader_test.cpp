#include <ThostFtdcMdReplay.h>
#include <ThostFtdcTraderApi.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cfloat>
#include <chrono>
#include <cstring>
#include <future>

namespace {
using Depth = CThostFtdcDepthMarketDataField;
using Info = CThostFtdcRspInfoField;
template<class T> T wait(std::promise<T>& signal) {
  auto result = signal.get_future();
  assert(result.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  return result.get();
}
template<class Spi> struct Client : Spi {
  std::promise<void> connected, logged;
  void OnFrontConnected() override { connected.set_value(); }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* row, Info* e, int id, bool last) override {
    assert(row && !e->ErrorID && last && id == 1);
    logged.set_value();
  }
  template<class Api> void start(Api* api, char* front) {
    api->RegisterSpi(this);
    api->RegisterFront(front);
    api->Init();
    wait(connected);
    CThostFtdcReqUserLoginField login{};
    std::strcpy(login.BrokerID, "9999");
    std::strcpy(login.UserID, "10");
    assert(api->ReqUserLogin(&login, 1) == 0);
    wait(logged);
  }
};
struct Trader final : Client<CThostFtdcTraderSpi> {
  std::promise<Depth> snapshot;
  std::promise<void> checked;
  void OnRspQryDepthMarketData(Depth* row, Info* e, int id, bool last) override {
    assert(row && !e->ErrorID && last && id == 3);
    snapshot.set_value(*row);
  }
  void OnRspQryOrder(CThostFtdcOrderField* row, Info* e, int id, bool last) override {
    assert(row && !e->ErrorID && last && id == 4 && !std::strcmp(row->OrderRef,"42"));
    assert(row->VolumeTraded == 1 && row->VolumeTotal == 2);
    checked.set_value();
  }
};
struct Market final : Client<CThostFtdcMdSpi> {
  std::promise<void> subscribed, stopped;
  std::promise<Depth> pushed;
  int ticks{};
  void OnRspSubMarketData(CThostFtdcSpecificInstrumentField* row, Info* e, int, bool last) override {
    assert(row && !e->ErrorID && last && !std::strcmp(row->InstrumentID,"TEST99"));
    subscribed.set_value();
  }
  void OnRtnDepthMarketData(Depth* row) override {
    assert(row && ++ticks == 1);
    pushed.set_value(*row);
  }
  void OnRspUnSubMarketData(CThostFtdcSpecificInstrumentField* row, Info* e, int, bool last) override {
    assert(row && !e->ErrorID && last && ticks == 1);
    stopped.set_value();
  }
};
} // namespace

int main() {
  Trader trader;
  Market market;
  auto* td = CThostFtdcTraderApi::CreateFtdcTraderApi();
  auto* md = CThostFtdcMdApi::CreateFtdcMdApi();
  auto* replay = dynamic_cast<CThostFtdcMdReplay*>(md);
  assert(td && replay);
  char feed[] = "sim://replay", front[] = "sim://partial", symbol[] = "TEST99";
  char* ids[] = {symbol};
  market.start(md, feed);
  assert(md->SubscribeMarketData(ids, 1) == 0);
  wait(market.subscribed);
  trader.start(td, front);
  CThostFtdcInputOrderField order{};
  std::strcpy(order.BrokerID, "9999");
  std::strcpy(order.InvestorID, "10");
  std::strcpy(order.InstrumentID, symbol);
  std::strcpy(order.OrderRef, "42");
  order.Direction = THOST_FTDC_D_Buy;
  order.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
  order.CombHedgeFlag[0] = THOST_FTDC_HF_Speculation;
  order.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
  order.LimitPrice = 117;
  order.VolumeTotalOriginal = 3;
  order.TimeCondition = THOST_FTDC_TC_GFD;
  order.VolumeCondition = THOST_FTDC_VC_AV;
  order.MinVolume = 1;
  order.ContingentCondition = THOST_FTDC_CC_Immediately;
  order.ForceCloseReason = THOST_FTDC_FCC_NotForceClose;
  assert(td->ReqOrderInsert(&order, 2) == 0);

  // The trader worker processes the query after filling one lot. Only an
  // explicit copy crosses into MD. Unsubscribe fences prior MD deliveries.
  CThostFtdcQryDepthMarketDataField query{};
  std::strcpy(query.InstrumentID, symbol);
  assert(td->ReqQryDepthMarketData(&query, 3) == 0);
  const auto expected = wait(trader.snapshot);
  assert(expected.LastPrice == 117 && expected.Volume == 1 && expected.Turnover == 117);
  assert(expected.BidPrice1 == 117 && expected.BidVolume1 == 2 && expected.AskPrice1 == DBL_MAX);
  auto copy = expected;
  assert(replay->ReplayRtnDepthMarketData(&copy) == 0);
  copy = {};
  assert(md->UnSubscribeMarketData(ids, 1) == 0);
  wait(market.stopped);
  const auto got = wait(market.pushed);
  assert(!std::strcmp(got.InstrumentID, symbol) && !std::strcmp(got.ExchangeID, expected.ExchangeID));
  assert(!std::strcmp(got.TradingDay, expected.TradingDay) && !std::strcmp(got.UpdateTime, expected.UpdateTime));
  assert(got.LastPrice == expected.LastPrice && got.Volume == expected.Volume && got.Turnover == expected.Turnover);
  assert(got.BidPrice1 == expected.BidPrice1 && got.BidVolume1 == expected.BidVolume1);
  assert(got.AskPrice1 == expected.AskPrice1 && got.AskVolume1 == expected.AskVolume1);

  CThostFtdcQryOrderField orders{};
  std::strcpy(orders.BrokerID, order.BrokerID);
  std::strcpy(orders.InvestorID, order.InvestorID);
  assert(td->ReqQryOrder(&orders, 4) == 0);
  wait(trader.checked);
  md->RegisterSpi(nullptr);
  md->Release();
  td->RegisterSpi(nullptr);
  td->Release();
}

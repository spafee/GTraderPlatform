// Compile as an ordinary CTP client. No GTrader headers or manual dispatch.
#include <ThostFtdcTraderApi.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <cfloat>
#include <cstring>
#include <future>
#include <iostream>

namespace {
template<class T> T investor() {
  T r{};
  std::strcpy(r.BrokerID, "9999");
  std::strcpy(r.InvestorID, "10");
  return r;
}
struct Client final : CThostFtdcTraderSpi {
  CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi();
  std::promise<void> done;
  int front{}, session{}, trades{}, queries{};
  void OnFrontConnected() override {
    CThostFtdcReqUserLoginField login{};
    std::strcpy(login.BrokerID, "9999");
    std::strcpy(login.UserID, "10");
    assert(api->ReqUserLogin(&login, 1) == 0);
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* r, CThostFtdcRspInfoField* e,
                      int id, bool last) override {
    assert(id == 1 && last && !e->ErrorID && r);
    assert(!std::strcmp(api->GetTradingDay(), r->TradingDay));
    front = r->FrontID;
    session = r->SessionID;
    auto confirm = investor<CThostFtdcSettlementInfoConfirmField>();
    assert(api->ReqSettlementInfoConfirm(&confirm, 2) == 0);
  }
  void OnRspSettlementInfoConfirm(CThostFtdcSettlementInfoConfirmField*, CThostFtdcRspInfoField* e,
                                  int id, bool last) override {
    assert(id == 2 && last && !e->ErrorID);
    auto o = investor<CThostFtdcInputOrderField>();
    std::strcpy(o.InstrumentID, "TEST99");
    std::strcpy(o.OrderRef, "000042");
    o.Direction = THOST_FTDC_D_Buy;
    o.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    o.CombHedgeFlag[0] = THOST_FTDC_HF_Speculation;
    o.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    o.LimitPrice = 100;
    o.VolumeTotalOriginal = 3;
    o.TimeCondition = THOST_FTDC_TC_GFD;
    o.VolumeCondition = THOST_FTDC_VC_AV;
    o.MinVolume = 1;
    o.ContingentCondition = THOST_FTDC_CC_Immediately;
    o.ForceCloseReason = THOST_FTDC_FCC_NotForceClose;
    assert(api->ReqOrderInsert(&o, 3) == 0);
    assert(api->ReqOrderInsert(&o, 4) == 0);
  }
  void OnRspOrderInsert(CThostFtdcInputOrderField* r, CThostFtdcRspInfoField* e,
                        int id, bool last) override {
    assert(id == 4 && e->ErrorID && last && !std::strcmp(r->OrderRef, "000042"));
    ++queries;
  }
  void OnRtnTrade(CThostFtdcTradeField* r) override {
    assert(!std::strcmp(r->OrderRef, "000042") && r->Volume == 1 && r->Price == 100);
    ++trades;
  }
  void OnRtnOrder(CThostFtdcOrderField* r) override {
    assert(r->FrontID == front && r->SessionID == session && r->OrderSysID[0]);
    assert(!std::strcmp(r->OrderRef, "000042"));
    std::cout << r->OrderRef << " status=" << r->OrderStatus << " filled=" << r->VolumeTraded << '\n';
    if (r->OrderStatus == THOST_FTDC_OST_PartTradedQueueing &&
        r->OrderSubmitStatus == THOST_FTDC_OSS_Accepted) {
      auto action = investor<CThostFtdcInputOrderActionField>();
      action.FrontID = front;
      action.SessionID = session;
      std::strcpy(action.OrderRef, r->OrderRef);
      action.ActionFlag = THOST_FTDC_AF_Delete;
      assert(api->ReqOrderAction(&action, 5) == 0);
    } else if (r->OrderStatus == THOST_FTDC_OST_Canceled) {
      assert(r->VolumeTraded == 1 && trades == 1);
      auto order = investor<CThostFtdcQryOrderField>();
      std::strcpy(order.OrderSysID, r->OrderSysID);
      auto trade = investor<CThostFtdcQryTradeField>();
      auto pos = investor<CThostFtdcQryInvestorPositionField>();
      auto funds = investor<CThostFtdcQryTradingAccountField>();
      assert(api->ReqQryOrder(&order, 6) == 0);
      assert(api->ReqQryTrade(&trade, 7) == 0);
      assert(api->ReqQryInvestorPosition(&pos, 8) == 0);
      assert(api->ReqQryTradingAccount(&funds, 9) == 0);
      std::strcpy(order.InstrumentID, "OTHER");
      assert(api->ReqQryOrder(&order, 10) == 0);
    }
    r->OrderRef[0] = 0; // A mutable SPI argument must not modify the book.
  }
  void OnRspQryOrder(CThostFtdcOrderField* r, CThostFtdcRspInfoField* e, int id, bool last) override {
    assert(last && !e->ErrorID);
    if (id == 6) {
      assert(r && r->OrderStatus == THOST_FTDC_OST_Canceled && !std::strcmp(r->OrderRef, "000042"));
      ++queries;
    } else {
      assert(id == 10 && !r && queries == 5);
      done.set_value();
    }
  }
  void OnRspQryTrade(CThostFtdcTradeField* r, CThostFtdcRspInfoField* e, int id, bool last) override {
    assert(last && id == 7 && !e->ErrorID && r && r->Volume == 1);
    ++queries;
  }
  void OnRspQryInvestorPosition(CThostFtdcInvestorPositionField* r, CThostFtdcRspInfoField* e,
                                int id, bool last) override {
    assert(last && id == 8 && !e->ErrorID && r && r->Position == 1 && r->PositionProfit == DBL_MAX && r->PosiDirection == THOST_FTDC_PD_Long);
    ++queries;
  }
  void OnRspQryTradingAccount(CThostFtdcTradingAccountField* r, CThostFtdcRspInfoField* e,
                              int id, bool last) override {
    assert(id == 9 && last && !r && e->ErrorID);
    ++queries;
  }
};
} // namespace

int main() {
  struct RejectNetwork final : CThostFtdcTraderSpi {
    bool rejected{};
    void OnFrontDisconnected(int) override { rejected = true; }
  } rejected;
  auto* invalid = CThostFtdcTraderApi::CreateFtdcTraderApi();
  char unsupported[] = "unsupported://offline";
  invalid->RegisterSpi(&rejected);
  invalid->RegisterFront(unsupported);
  invalid->Init();
  assert(invalid->Join() == 0 && rejected.rejected);
  invalid->Release();

  Client client;
  auto* api = client.api;
  auto done = client.done.get_future();
  char front[] = "sim://partial";
  api->RegisterSpi(&client);
  api->RegisterFront(front);
  api->SubscribePrivateTopic(THOST_TERT_QUICK);
  api->SubscribePublicTopic(THOST_TERT_QUICK);
  api->Init();
  const auto status = done.wait_for(std::chrono::seconds(5));
  api->RegisterSpi(nullptr);
  api->Release();
  return status == std::future_status::ready ? 0 : 1;
}

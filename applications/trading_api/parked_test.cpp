#include <ThostFtdcTraderApi.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <cstring>
#include <future>

namespace {
template<class T> T request() {
  T r{};
  std::strcpy(r.BrokerID, "9999");
  std::strcpy(r.InvestorID, "10");
  return r;
}

template<class T> T order(const char* ref) {
  auto r = request<T>();
  std::strcpy(r.InstrumentID, "TEST99");
  std::strcpy(r.OrderRef, ref);
  r.Direction = THOST_FTDC_D_Buy;
  r.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
  r.CombHedgeFlag[0] = THOST_FTDC_HF_Speculation;
  r.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
  r.LimitPrice = 100;
  r.VolumeTotalOriginal = 3;
  r.TimeCondition = THOST_FTDC_TC_GFD;
  r.VolumeCondition = THOST_FTDC_VC_AV;
  r.MinVolume = 1;
  r.ContingentCondition = THOST_FTDC_CC_Immediately;
  r.ForceCloseReason = THOST_FTDC_FCC_NotForceClose;
  return r;
}

struct Client final : CThostFtdcTraderSpi {
  CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi();
  std::promise<void> done;
  int sequence{};
  void check(int id, int expected, bool last, CThostFtdcRspInfoField* e, bool error = false) {
    assert(id == expected && id == ++sequence && last && bool(e->ErrorID) == error);
  }
  void OnFrontConnected() override {
    CThostFtdcReqUserLoginField r{};
    std::strcpy(r.UserID, "10");
    std::strcpy(r.BrokerID, "9999");
    assert(api->ReqUserLogin(&r, 1) == 0);
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField*, CThostFtdcRspInfoField* e, int id, bool last) override {
    check(id, 1, last, e);
    auto parked = order<CThostFtdcParkedOrderField>("000042");
    assert(api->ReqParkedOrderInsert(&parked, 2) == 0);
    assert(api->ReqParkedOrderInsert(&parked, 3) == 0);
    auto query = request<CThostFtdcQryParkedOrderField>();
    assert(api->ReqQryParkedOrder(&query, 4) == 0);
  }
  void OnRspParkedOrderInsert(CThostFtdcParkedOrderField* r, CThostFtdcRspInfoField* e,
                              int id, bool last) override {
    if (id == 3) {
      check(id, 3, last, e, true);
      assert(r->ErrorID == e->ErrorID);
      return;
    }
    check(id, 2, last, e);
    assert(r->ParkedOrderID[0] && r->Status == THOST_FTDC_PAOS_NotSend);
    r->OrderRef[0] = 0; // Must not affect the retained row.
  }
  void OnRspQryParkedOrder(CThostFtdcParkedOrderField* r, CThostFtdcRspInfoField* e,
                           int id, bool last) override {
    if (id == 8) {
      check(id, 8, last, e);
      assert(!r);
      auto live = order<CThostFtdcInputOrderField>("000043");
      assert(api->ReqOrderInsert(&live, 100) == 0);
      return;
    }
    check(id, 4, last, e);
    assert(r && !std::strcmp(r->OrderRef, "000042"));
    auto remove = request<CThostFtdcRemoveParkedOrderField>();
    std::strcpy(remove.ParkedOrderID, r->ParkedOrderID);
    std::strcpy(remove.InvestorID, "11");
    assert(api->ReqRemoveParkedOrder(&remove, 5) == 0);
    std::strcpy(remove.InvestorID, "10");
    assert(api->ReqRemoveParkedOrder(&remove, 6) == 0);
    assert(api->ReqRemoveParkedOrder(&remove, 7) == 0);
    auto query = request<CThostFtdcQryParkedOrderField>();
    assert(api->ReqQryParkedOrder(&query, 8) == 0);
  }
  void OnRspRemoveParkedOrder(CThostFtdcRemoveParkedOrderField*, CThostFtdcRspInfoField* e,
                              int id, bool last) override {
    assert(id >= 5 && id <= 7);
    check(id, id, last, e, id != 6);
  }
  void OnRtnOrder(CThostFtdcOrderField* r) override {
    assert(sequence == 8 && !std::strcmp(r->OrderRef, "000043"));
    assert(r->OrderStatus == THOST_FTDC_OST_NoTradeQueueing);
    auto action = request<CThostFtdcParkedOrderActionField>();
    action.ActionFlag = THOST_FTDC_AF_Delete;
    std::strcpy(action.ExchangeID, r->ExchangeID);
    std::strcpy(action.OrderSysID, r->OrderSysID);
    assert(api->ReqParkedOrderAction(&action, 9) == 0);
    auto query = request<CThostFtdcQryParkedOrderActionField>();
    assert(api->ReqQryParkedOrderAction(&query, 10) == 0);
  }
  void OnRtnTrade(CThostFtdcTradeField*) override { assert(false); }
  void OnRspParkedOrderAction(CThostFtdcParkedOrderActionField* r, CThostFtdcRspInfoField* e,
                              int id, bool last) override {
    check(id, 9, last, e);
    assert(r->ParkedOrderActionID[0] && r->Status == THOST_FTDC_PAOS_NotSend);
  }
  void OnRspQryParkedOrderAction(CThostFtdcParkedOrderActionField* r, CThostFtdcRspInfoField* e,
                                 int id, bool last) override {
    if (id == 12) {
      check(id, 12, last, e);
      assert(!r);
      auto query = request<CThostFtdcQryOrderField>();
      assert(api->ReqQryOrder(&query, 13) == 0);
      return;
    }
    check(id, 10, last, e);
    assert(r && !std::strcmp(r->OrderRef, "000043"));
    auto remove = request<CThostFtdcRemoveParkedOrderActionField>();
    std::strcpy(remove.ParkedOrderActionID, r->ParkedOrderActionID);
    assert(api->ReqRemoveParkedOrderAction(&remove, 11) == 0);
    auto query = request<CThostFtdcQryParkedOrderActionField>();
    assert(api->ReqQryParkedOrderAction(&query, 12) == 0);
  }
  void OnRspRemoveParkedOrderAction(CThostFtdcRemoveParkedOrderActionField*, CThostFtdcRspInfoField* e,
                                    int id, bool last) override {
    check(id, 11, last, e);
  }
  void OnRspQryOrder(CThostFtdcOrderField* r, CThostFtdcRspInfoField* e, int id, bool last) override {
    check(id, 13, last, e);
    assert(r && r->OrderStatus == THOST_FTDC_OST_NoTradeQueueing && r->VolumeTotal == 3);
    done.set_value();
  }
};
} // namespace

int main() {
  Client client;
  auto done = client.done.get_future();
  char front[] = "sim://offline";
  client.api->RegisterSpi(&client);
  client.api->RegisterFront(front);
  client.api->SubscribePrivateTopic(THOST_TERT_QUICK);
  client.api->Init();
  const auto status = done.wait_for(std::chrono::seconds(5));
  client.api->RegisterSpi(nullptr);
  client.api->Release();
  return status == std::future_status::ready ? 0 : 1;
}

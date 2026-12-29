// Standalone C++17 client. All requests and SPI rows use the original SDK.
#include <ThostFtdcTraderApi.h>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <cstring>
#include <future>
#include <string>
#include <thread>

namespace {
template<class T> T investor() {
  T row{};
  std::strcpy(row.BrokerID, "9999");
  std::strcpy(row.InvestorID, "10");
  return row;
}

struct Client final : CThostFtdcTraderSpi {
  CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi();
  const std::thread::id caller = std::this_thread::get_id();
  std::promise<void> done;
  std::string tradeID;
  int next = 1;
  bool statusReceived{};

  void response(CThostFtdcRspInfoField* info, int id, bool last, int expected) {
    assert(id == expected && id == next && last && info && !info->ErrorID);
    ++next;
  }
  void OnFrontConnected() override {
    assert(std::this_thread::get_id() != caller);
    CThostFtdcReqUserLoginField login{};
    std::strcpy(login.BrokerID, "9999");
    std::strcpy(login.UserID, "10");
    assert(api->ReqUserLogin(&login, 1) == 0);
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* r, CThostFtdcRspInfoField* e,
                      int id, bool last) override {
    assert(std::this_thread::get_id() != caller);
    response(e, id, last, 1);
    assert(r && r->FrontID && r->SessionID && !std::strcmp(r->TradingDay, api->GetTradingDay()));
    auto qry = investor<CThostFtdcQrySettlementInfoConfirmField>();
    auto confirm = investor<CThostFtdcSettlementInfoConfirmField>();
    assert(api->ReqQrySettlementInfoConfirm(&qry, 2) == 0);
    assert(api->ReqSettlementInfoConfirm(&confirm, 3) == 0);
    assert(api->ReqQrySettlementInfoConfirm(&qry, 4) == 0);
  }
  void OnRtnInstrumentStatus(CThostFtdcInstrumentStatusField* r) override {
    assert(r && !std::strcmp(r->InstrumentID, "TEST99") && !std::strcmp(r->ExchangeID, "SIM"));
    assert(r->InstrumentStatus == THOST_FTDC_IS_Continous);
    statusReceived = true;
  }
  void OnRspSettlementInfoConfirm(CThostFtdcSettlementInfoConfirmField* r,
                                  CThostFtdcRspInfoField* e, int id, bool last) override {
    response(e, id, last, 3);
    assert(r && !std::strcmp(r->ConfirmDate, api->GetTradingDay()));
    r->ConfirmDate[0] = 0; // Mutating an SPI copy must not erase the stored record.
  }
  void OnRspQrySettlementInfoConfirm(CThostFtdcSettlementInfoConfirmField* r,
                                     CThostFtdcRspInfoField* e, int id, bool last) override {
    if (id == 2) {
      response(e, id, last, 2);
      assert(!r);
      return;
    }
    response(e, id, last, 4);
    assert(r && !std::strcmp(r->ConfirmDate, api->GetTradingDay()) && r->ConfirmTime[0]);
    assert(!std::strcmp(r->AccountID, "10") && !std::strcmp(r->CurrencyID, "CNY"));
    auto user = investor<CThostFtdcQryInvestorField>();
    auto code = investor<CThostFtdcQryTradingCodeField>();
    std::strcpy(code.ExchangeID, "SIM");
    CThostFtdcQryExchangeField exchange{};
    std::strcpy(exchange.ExchangeID, "SIM");
    CThostFtdcQryProductField product{};
    std::strcpy(product.ProductID, "TEST");
    CThostFtdcQryClassifiedInstrumentField instrument{};
    std::strcpy(instrument.InstrumentID, "TEST99");
    auto max = investor<CThostFtdcQryMaxOrderVolumeField>();
    std::strcpy(max.InstrumentID, "TEST99");
    std::strcpy(max.ExchangeID, "SIM");
    max.Direction = THOST_FTDC_D_Buy;
    max.OffsetFlag = THOST_FTDC_OF_Open;
    max.HedgeFlag = THOST_FTDC_HF_Speculation;
    assert(api->ReqQryInvestor(&user, 5) == 0);
    assert(api->ReqQryTradingCode(&code, 6) == 0);
    assert(api->ReqQryExchange(&exchange, 7) == 0);
    assert(api->ReqQryProduct(&product, 8) == 0);
    assert(api->ReqQryClassifiedInstrument(&instrument, 9) == 0);
    assert(api->ReqQryMaxOrderVolume(&max, 10) == 0);
  }
  void OnRspQryInvestor(CThostFtdcInvestorField* r, CThostFtdcRspInfoField* e,
                        int id, bool last) override {
    response(e, id, last, 5);
    assert(r && !std::strcmp(r->BrokerID, "9999") && !std::strcmp(r->InvestorID, "10"));
  }
  void OnRspQryTradingCode(CThostFtdcTradingCodeField* r, CThostFtdcRspInfoField* e,
                           int id, bool last) override {
    response(e, id, last, 6);
    assert(r && !std::strcmp(r->ClientID, "10") && !std::strcmp(r->ExchangeID, "SIM"));
  }
  void OnRspQryExchange(CThostFtdcExchangeField* r, CThostFtdcRspInfoField* e,
                        int id, bool last) override {
    response(e, id, last, 7);
    assert(r && !std::strcmp(r->ExchangeID, "SIM"));
  }
  void OnRspQryProduct(CThostFtdcProductField* r, CThostFtdcRspInfoField* e,
                       int id, bool last) override {
    response(e, id, last, 8);
    assert(r && !std::strcmp(r->ProductID, "TEST") && r->ProductClass == THOST_FTDC_PC_Futures);
  }
  void OnRspQryClassifiedInstrument(CThostFtdcInstrumentField* r, CThostFtdcRspInfoField* e,
                                    int id, bool last) override {
    response(e, id, last, 9);
    assert(r && !std::strcmp(r->InstrumentID, "TEST99") && !std::strcmp(r->ProductID, "TEST"));
  }
  void OnRspQryMaxOrderVolume(CThostFtdcQryMaxOrderVolumeField* r, CThostFtdcRspInfoField* e,
                              int id, bool last) override {
    response(e, id, last, 10);
    assert(r && r->MaxVolume == 100 && r->Direction == THOST_FTDC_D_Buy);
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
    assert(api->ReqOrderInsert(&o, 100) == 0);
  }
  void OnRtnTrade(CThostFtdcTradeField* r) override {
    assert(r && r->TradeID[0] && r->Price == 100 && r->Volume == 1 && tradeID.empty());
    tradeID = r->TradeID;
    auto detail = investor<CThostFtdcQryInvestorPositionDetailField>();
    std::strcpy(detail.InstrumentID, "TEST99");
    auto combo = investor<CThostFtdcQryInvestorPositionCombineDetailField>();
    assert(api->ReqQryInvestorPositionDetail(&detail, 11) == 0);
    assert(api->ReqQryInvestorPositionCombineDetail(&combo, 12) == 0);
  }
  void OnRspQryInvestorPositionDetail(CThostFtdcInvestorPositionDetailField* r,
                                     CThostFtdcRspInfoField* e, int id, bool last) override {
    response(e, id, last, 11);
    assert(r && !std::strcmp(r->InstrumentID, "TEST99") && tradeID == r->TradeID);
    assert(r->Volume == 1 && r->OpenPrice == 100 && r->Margin == 1000);
  }
  void OnRspQryInvestorPositionCombineDetail(CThostFtdcInvestorPositionCombineDetailField* r,
                                            CThostFtdcRspInfoField* e, int id, bool last) override {
    response(e, id, last, 12);
    assert(!r && statusReceived);
    CThostFtdcQryInstrumentField q{};
    std::strcpy(q.ProductID, "TEST");
    std::strcpy(q.InstrumentID, "TEST99");
    assert(api->ReqQryInstrument(&q, 13) == 0);
    std::strcpy(q.ExchangeID, "OTHER");
    assert(api->ReqQryInstrument(&q, 14) == 0);
    auto margin = investor<CThostFtdcQryInstrumentMarginRateField>();
    std::strcpy(margin.InstrumentID, "TEST99");
    assert(api->ReqQryInstrumentMarginRate(&margin, 15) == 0);
    auto fees = investor<CThostFtdcQryInstrumentCommissionRateField>();
    std::strcpy(fees.InstrumentID, "TEST99");
    assert(api->ReqQryInstrumentCommissionRate(&fees, 16) == 0);
    auto wrong = investor<CThostFtdcQryTradingAccountField>();
    std::strcpy(wrong.AccountID, "11");
    assert(api->ReqQryTradingAccount(&wrong, 17) == 0);
  }
  void OnRspQryInstrument(CThostFtdcInstrumentField* r, CThostFtdcRspInfoField* e,
                          int id, bool last) override {
    response(e, id, last, r ? 13 : 14);
    if (r) {
      assert(!std::strcmp(r->ExchangeID, "SIM") && !std::strcmp(r->ProductID, "TEST"));
      assert(!std::strcmp(r->InstrumentID, "TEST99") && r->IsTrading);
      assert(r->VolumeMultiple == 1 && r->PriceTick == 1 && r->MaxLimitOrderVolume == 100);
    }
  }
  void OnRspQryInstrumentMarginRate(CThostFtdcInstrumentMarginRateField* r,
                                    CThostFtdcRspInfoField* e, int id, bool last) override {
    response(e, id, last, 15);
    assert(r && r->LongMarginRatioByVolume == 1000 && r->ShortMarginRatioByVolume == 1000);
  }
  void OnRspQryInstrumentCommissionRate(CThostFtdcInstrumentCommissionRateField* r,
                                        CThostFtdcRspInfoField* e, int id, bool last) override {
    response(e, id, last, 16);
    assert(r && r->OpenRatioByVolume == 1 && r->OpenRatioByMoney == 0);
  }
  void OnRspQryTradingAccount(CThostFtdcTradingAccountField* r, CThostFtdcRspInfoField* e,
                              int id, bool last) override {
    assert(next == 17 && id == next && !r && e && e->ErrorID && last);
    done.set_value();
  }
};
} // namespace

int main() {
  Client client;
  auto* api = client.api;
  auto done = client.done.get_future();
  char front[] = "sim://partial";
  api->RegisterSpi(&client);
  api->RegisterFront(front);
  api->SubscribePrivateTopic(THOST_TERT_QUICK);
  api->SubscribePublicTopic(THOST_TERT_QUICK);
  api->Init();
  auto status = done.wait_for(std::chrono::seconds(5));
  api->RegisterSpi(nullptr);
  api->Release();
  return status == std::future_status::ready ? 0 : 1;
}

#include <ThostFtdcTraderApi.h>
#include "ctp_features.inc"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <cstring>
#include <future>
#include <string>

namespace {
bool same(const char* a, const char* b) { return std::strcmp(a, b) == 0; }
template<class T> T broker() {
  T r{};
  std::strcpy(r.BrokerID, "9999");
  return r;
}
template<class T> T owner() {
  auto r = broker<T>();
  std::strcpy(r.InvestorID, "10");
  return r;
}
struct Replacement final : CThostFtdcTraderSpi {
  std::promise<void> done;
  void OnRspQryCombLeg(CThostFtdcCombLegField*, CThostFtdcRspInfoField*, int, bool) override {
    assert(false && "an in-flight query cannot move to a replacement SPI");
  }
  void OnRspQryExchange(CThostFtdcExchangeField* r, CThostFtdcRspInfoField* e,
                        int id, bool last) override {
    assert(id == 31 && r && e && !e->ErrorID && last);
    done.set_value();
  }
};
struct Client final : CThostFtdcTraderSpi {
  CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi();
  Replacement replacement;
  int next = 1, part{}, canceled{}, tokens{};
#ifdef GTRADER_CTP_SEQUENCE
  int nextSequence{1};
  bool announced{};
  void OnRtnPrivateSeqNo(int seq) override {
    assert(!announced && seq == nextSequence);
    ++nextSequence;
    announced = true;
  }
  void expectSequence() {
    assert(announced);
    announced = false;
  }
#else
  void expectSequence() {}
#endif
  void OnRtnTradingNotice(CThostFtdcTradingNoticeInfoField*) override { expectSequence(); }
  void OnRtnTrade(CThostFtdcTradeField*) override { expectSequence(); }
  std::string statement;
  void OnFrontConnected() override {
    auto login = broker<CThostFtdcReqUserLoginField>();
    std::strcpy(login.UserID, "10");
    assert(api->ReqUserLogin(&login, 1) == 0);
  }
  void verify(int id, int expected, CThostFtdcRspInfoField* e, bool last, int total=1, bool ok=true) {
    assert(next == id && id == expected && e && (e->ErrorID == 0) == ok);
    ++part;
    assert(last == (part == total));
    if (last) { ++next; part=0; }
  }
  void place(const char* ref, double price, int qty) {
    auto r = owner<CThostFtdcInputOrderField>();
    std::strcpy(r.OrderRef, ref);
    std::strcpy(r.InstrumentID, "TEST99");
    r.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    r.Direction = THOST_FTDC_D_Buy;
    r.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    r.CombHedgeFlag[0] = THOST_FTDC_HF_Speculation;
    r.LimitPrice = price;
    r.VolumeTotalOriginal = qty;
    r.TimeCondition = THOST_FTDC_TC_GFD;
    r.VolumeCondition = THOST_FTDC_VC_AV;
    r.ContingentCondition = THOST_FTDC_CC_Immediately;
    r.ForceCloseReason = THOST_FTDC_FCC_NotForceClose;
    assert(api->ReqOrderInsert(&r, 100 + qty) == 0);
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* row, CThostFtdcRspInfoField* e,
                      int id, bool last) override {
    verify(id, 1, e, last);
    assert(row);
    place("1",100,3);
    place("2",110,2);
#define SEND(name, init, n) { auto r = init<CThostFtdc##name##Field>(); assert(api->Req##name(&r,n)==0); }
    SEND(QryTraderOffer, Ctor, 2)
    SEND(QryCFMMCTradingAccountKey, owner, 3)
    SEND(QueryCFMMCTradingAccountToken, owner, 4)
    SEND(QryEWarrantOffset, owner, 5)
    SEND(QryInvestUnit, owner, 6)
    SEND(QryCombLeg, Ctor, 7)
    SEND(QryCombInstrumentGuard, broker, 8)
    SEND(QryCombPromotionParam, Ctor, 9)
    SEND(QryBrokerTradingParams, owner, 10)
    SEND(QryBrokerTradingAlgos, broker, 11)
    SEND(QryExchangeMarginRate, broker, 12)
    SEND(QryExchangeMarginRateAdjust, broker, 13)
    SEND(QryExchangeRate, broker, 14)
    SEND(QryProductExchRate, Ctor, 15)
    SEND(QryProductGroup, Ctor, 16)
    SEND(QryMMInstrumentCommissionRate, owner, 17)
    SEND(QryInstrumentOrderCommRate, owner, 18)
    SEND(QryMMOptionInstrCommRate, owner, 19)
    SEND(QryOptionInstrCommRate, owner, 20)
    auto cost = owner<CThostFtdcQryOptionInstrTradeCostField>();
    cost.InputPrice = 12;
    cost.UnderlyingPrice = 80;
    assert(api->ReqQryOptionInstrTradeCost(&cost,21)==0);
    SEND(QrySettlementInfo, owner, 22)
    CThostFtdcQryDepthMarketDataField depth{};
    std::strcpy(depth.InstrumentID, "TEST99");
    assert(api->ReqQryDepthMarketData(&depth,23)==0);
    auto batch = owner<CThostFtdcInputBatchOrderActionField>();
    std::strcpy(batch.ExchangeID, "SIM");
    batch.FrontID = 1;
    assert(api->ReqBatchOrderAction(&batch,24)==0);
    batch.SessionID = 1;
    assert(api->ReqBatchOrderAction(&batch,25)==0);
    assert(api->ReqQryDepthMarketData(&depth,26)==0);
    SEND(QryTradingAccount, owner, 27)
    SEND(QryInstrument, Ctor, 28)
    std::strcpy(cost.InstrumentID, "OTHER");
    assert(api->ReqQryOptionInstrTradeCost(&cost,29)==0);
    SEND(QryCombLeg, Ctor, 30)
#undef SEND
  }
  template<class T> static T Ctor() { return {}; }
#define CHECK_ROW(name, number, condition) \
  void OnRspQry##name(CThostFtdc##name##Field* r, CThostFtdcRspInfoField* e, int id, bool last) override { \
    verify(id, number, e, last); assert(r && (condition)); \
  }
  CHECK_ROW(TraderOffer, 2, same(r->MaxTradeID,"2") && !r->Password[0])
  CHECK_ROW(CFMMCTradingAccountKey, 3, r->KeyID == 1 && same(r->CurrentKey,"SIM-ONLY-KEY"))
  CHECK_ROW(EWarrantOffset, 5, r->Volume == 1 && same(r->InstrumentID,"TEST98"))
  CHECK_ROW(InvestUnit, 6, same(r->InvestUnitID,"UNIT1") && same(r->AccountID,"10"))
  CHECK_ROW(CombInstrumentGuard, 8, r->GuarantRatio == 1 && same(r->InstrumentID,"TEST-SPD"))
  CHECK_ROW(CombPromotionParam, 9, r->Xparameter == 1)
  CHECK_ROW(BrokerTradingParams, 10, r->Algorithm == THOST_FTDC_AG_All)
  CHECK_ROW(BrokerTradingAlgos, 11, r->HandlePositionAlgoID == THOST_FTDC_HPA_Base)
  CHECK_ROW(ExchangeMarginRate, 12, r->LongMarginRatioByVolume == 1000)
  CHECK_ROW(ExchangeMarginRateAdjust, 13, r->ExchShortMarginRatioByVolume == 1000)
  CHECK_ROW(ExchangeRate, 14, r->ExchangeRate == 1 && same(r->ToCurrencyID,"CNY"))
  CHECK_ROW(ProductExchRate, 15, r->ExchangeRate == 1 && same(r->QuoteCurrencyID,"CNY"))
  CHECK_ROW(ProductGroup, 16, same(r->ProductGroupID,"TEST"))
  CHECK_ROW(MMInstrumentCommissionRate, 17, r->OpenRatioByVolume == 1)
  CHECK_ROW(InstrumentOrderCommRate, 18, r->OrderCommByVolume == 0 && same(r->InstrumentID,"TEST99"))
  CHECK_ROW(MMOptionInstrCommRate, 19, r->StrikeRatioByVolume == 2)
  CHECK_ROW(OptionInstrCommRate, 20, r->OpenRatioByVolume == 1 && same(r->InstrumentID,"TEST99-C-100"))
  CHECK_ROW(TradingAccount, 27, r->FrozenMargin == 3000 && r->FrozenCommission == 3 && r->Balance == 1000008)
#undef CHECK_ROW
  void OnRspQueryCFMMCTradingAccountToken(CThostFtdcQueryCFMMCTradingAccountTokenField* r,
                          CThostFtdcRspInfoField* e, int id, bool last) override {
    verify(id, 4, e, last);
    assert(r && same(r->InvestorID,"10"));
  }
  void OnRtnCFMMCTradingAccountToken(CThostFtdcCFMMCTradingAccountTokenField* r) override {
    expectSequence();
    assert(r && r->KeyID == 1 && same(r->Token,"SIM-ONLY-TOKEN"));
    ++tokens;
  }
  void OnRspQryCombLeg(CThostFtdcCombLegField* r, CThostFtdcRspInfoField* e, int id, bool last) override {
    assert(r && r->LegID == part+1 && same(r->LegInstrumentID,part ? "TEST98" : "TEST99"));
    verify(id, id == 7 ? 7 : 30, e, last, 2);
    if (id == 30) {
      assert(!last && tokens == 1 && canceled == 2);
      api->RegisterSpi(&replacement);
      CThostFtdcQryExchangeField request{};
      assert(api->ReqQryExchange(&request, 31) == 0);
    }
  }
  void OnRspQryOptionInstrTradeCost(CThostFtdcOptionInstrTradeCostField* r, CThostFtdcRspInfoField* e,
                                  int id, bool last) override {
    verify(id, id == 21 ? 21 : 29, e, last);
    if (id == 21) assert(r && r->FixedMargin == 990 && r->MiniMargin == 500 && r->Royalty == 12);
    else assert(!r);
  }
  void OnRspQrySettlementInfo(CThostFtdcSettlementInfoField* r, CThostFtdcRspInfoField* e,
                              int id, bool last) override {
    assert(r && r->SequenceNo == part+1);
    statement += r->Content;
    verify(id, 22, e, last, 3);
    e->ErrorID = -1; // Each page has independent callback storage.
    if (last) assert(statement.find("Balance=1000008.") != std::string::npos);
  }
  void OnRspQryDepthMarketData(CThostFtdcDepthMarketDataField* r, CThostFtdcRspInfoField* e,
                               int id, bool last) override {
    verify(id, id == 23 ? 23 : 26, e, last);
    assert(r && r->Volume == 2 && r->LastPrice == 110 && r->AveragePrice == 105);
    if (id == 23) assert(r->BidPrice1 == 110 && r->BidVolume1 == 1 && r->BidPrice2 == 100 && r->BidVolume2 == 2);
    else assert(!r->BidVolume1 && canceled == 2);
  }
  void OnRtnOrder(CThostFtdcOrderField* r) override {
    expectSequence();
    if (r->OrderStatus == THOST_FTDC_OST_Canceled) ++canceled;
  }
  void OnRspBatchOrderAction(CThostFtdcInputBatchOrderActionField*, CThostFtdcRspInfoField* e,
                             int id, bool last) override {
    verify(id, id == 24 ? 24 : 25, e, last, 1, id == 25);
    assert(canceled == (id == 25 ? 2 : 0));
  }
  void OnRspQryInstrument(CThostFtdcInstrumentField* r, CThostFtdcRspInfoField* e,
                          int id, bool last) override {
    assert(r);
    if (part == 2) assert(r->OptionsType == THOST_FTDC_CP_CallOptions && r->StrikePrice == 100);
    if (part == 3) assert(r->ProductClass == THOST_FTDC_PC_Combination);
    verify(id, 28, e, last, 4);
  }
};
}
int main() {
  Client c;
  auto done = c.replacement.done.get_future();
  char address[] = "sim://partial";
  c.api->RegisterSpi(&c);
  c.api->RegisterFront(address);
  c.api->SubscribePrivateTopic(THOST_TERT_QUICK);
  c.api->Init();
  assert(done.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  c.api->RegisterSpi(nullptr);
  c.api->Release();
}

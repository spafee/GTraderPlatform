#include <ThostFtdcTraderApi.h>
#include "ctp_features.inc"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <cfloat>
#include <cstring>
#include <future>
#include <string>
#include <vector>

namespace {
template<class T> T investor() {
  T r{};
  std::strcpy(r.BrokerID, "9999");
  std::strcpy(r.InvestorID, "10");
  return r;
}
template<class T> T option() {
  auto r = investor<T>();
  std::strcpy(r.ExchangeID, "SIM");
  std::strcpy(r.InstrumentID, "TEST99-C-100");
  return r;
}
template<class T> T action() {
  auto r = investor<T>();
  r.FrontID = r.SessionID = 1;
  return r;
}
struct Client final : CThostFtdcTraderSpi {
  CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi();
  std::promise<void> done;
  std::vector<std::string> expected{"unused"};
  int next{1}, pushes{}, combRows{}, legs{}, models{};
  int quantities[2][2]{};
  int inquiryPushes{};
  void check(const char* name, int id, CThostFtdcRspInfoField* e, bool last) {
    assert(id == next && e && expected.at(id) == name);
    if (last) ++next;
  }
  void OnFrontConnected() override {
    auto q = investor<CThostFtdcQryExecOrderField>();
    assert(api->ReqQryExecOrder(&q, -1) == 0);
    CThostFtdcReqUserLoginField login{};
    std::strcpy(login.BrokerID, "9999");
    std::strcpy(login.UserID, "10");
    assert(api->ReqUserLogin(&login, 0) == 0);
  }
#define SEND(name, value) do { \
    int id = int(expected.size()); \
    expected.push_back(#name); \
    assert(api->Req##name(&value, id) == 0); \
  } while (false)
  void OnRspUserLogin(CThostFtdcRspUserLoginField* session, CThostFtdcRspInfoField* e,
                      int id, bool last) override {
    assert(session && e && !e->ErrorID && !id && last);
    auto exec = option<CThostFtdcInputExecOrderField>();
    std::strcpy(exec.ExecOrderRef, "0001");
    exec.Volume = 2;
    exec.HedgeFlag = THOST_FTDC_HF_Speculation;
    exec.OffsetFlag = THOST_FTDC_OF_Close;
    exec.PosiDirection = THOST_FTDC_PD_Long;
    exec.ActionType = THOST_FTDC_ACTP_Exec;
    exec.ReservePositionFlag = THOST_FTDC_EOPF_Reserve;
    exec.CloseFlag = THOST_FTDC_EOCF_NotToClose;
    SEND(ExecOrderInsert, exec);
    SEND(ExecOrderInsert, exec); // duplicate
    auto cancel = action<CThostFtdcInputExecOrderActionField>();
    cancel.ActionFlag = THOST_FTDC_AF_Delete;
    std::strcpy(cancel.ExecOrderRef, "0001");
    std::strcpy(cancel.ExchangeID, "SIM");
    std::strcpy(cancel.ExecOrderSysID, "wrong");
    SEND(ExecOrderAction, cancel);
    cancel.ExecOrderSysID[0] = 0;
    SEND(ExecOrderAction, cancel);
    SEND(ExecOrderAction, cancel); // terminal
    auto query = option<CThostFtdcQryExecOrderField>();
    std::strcpy(query.InsertTimeStart, "09:00:00");
    std::strcpy(query.InsertTimeEnd, "09:00:00");
    SEND(QryExecOrder, query);
    std::strcpy(query.InsertTimeStart, "08:00:00");
    std::strcpy(query.InsertTimeEnd, "08:59:59");
    SEND(QryExecOrder, query);
    std::strcpy(query.InvestorID, "11");
    SEND(QryExecOrder, query);

    auto inquiry = option<CThostFtdcInputForQuoteField>();
    std::strcpy(inquiry.ForQuoteRef, "2");
    SEND(ForQuoteInsert, inquiry);
    auto qInquiry = option<CThostFtdcQryForQuoteField>();
    SEND(QryForQuote, qInquiry);
    auto quote = option<CThostFtdcInputQuoteField>();
    std::strcpy(quote.QuoteRef, "3");
    std::strcpy(quote.ForQuoteSysID, "2");
    quote.AskVolume = quote.BidVolume = 2;
    quote.AskPrice = quote.BidPrice = 4;
    quote.AskHedgeFlag = quote.BidHedgeFlag = THOST_FTDC_HF_Speculation;
    quote.AskOffsetFlag = quote.BidOffsetFlag = THOST_FTDC_OF_Open;
    std::strcpy(quote.ClientID, "11");
    assert(api->ReqQuoteInsert(&quote, -2) == 0);
    std::strcpy(quote.ClientID, "10");
    SEND(QuoteInsert, quote); // crossed
    quote.AskPrice = 5;
    std::memset(quote.AskOrderRef, '9', sizeof quote.AskOrderRef);
    assert(api->ReqQuoteInsert(&quote, -3) == 0);
    std::strcpy(quote.AskOrderRef, "04");
    std::strcpy(quote.BidOrderRef, "4");
    assert(api->ReqQuoteInsert(&quote, -4) == 0);
    std::strcpy(quote.BidOrderRef, "5");
    SEND(QuoteInsert, quote);
    CThostFtdcQryDepthMarketDataField depth{};
    std::strcpy(depth.InstrumentID, "TEST99-C-100");
    assert(api->ReqQryDepthMarketData(&depth, -5) == 0);
    auto cancelQuote = option<CThostFtdcInputQuoteActionField>();
    cancelQuote.ActionFlag = THOST_FTDC_AF_Delete;
    std::strcpy(cancelQuote.QuoteSysID, "3");
    SEND(QuoteAction, cancelQuote);
    assert(api->ReqQryDepthMarketData(&depth, -6) == 0);
    auto qQuote = option<CThostFtdcQryQuoteField>();
    SEND(QryQuote, qQuote);

    auto close = option<CThostFtdcInputOptionSelfCloseField>();
    std::strcpy(close.OptionSelfCloseRef, "4");
    close.Volume = 1;
    close.HedgeFlag = THOST_FTDC_HF_Speculation;
    close.OptSelfCloseFlag = THOST_FTDC_OSCF_CloseSelfOptionPosition;
    SEND(OptionSelfCloseInsert, close);
    auto cancelClose = action<CThostFtdcInputOptionSelfCloseActionField>();
    cancelClose.ActionFlag = THOST_FTDC_AF_Delete;
    std::strcpy(cancelClose.OptionSelfCloseRef, "4");
    SEND(OptionSelfCloseAction, cancelClose);
    auto qClose = option<CThostFtdcQryOptionSelfCloseField>();
    SEND(QryOptionSelfClose, qClose);

    auto comb = investor<CThostFtdcInputCombActionField>();
    std::strcpy(comb.InstrumentID, "TEST-SPD");
    std::strcpy(comb.CombActionRef, "5");
    comb.Volume = 3;
    comb.Direction = THOST_FTDC_D_Buy;
    comb.HedgeFlag = THOST_FTDC_HF_Speculation;
    comb.CombDirection = THOST_FTDC_CMDR_UnComb;
    SEND(CombActionInsert, comb); // no matching combination
    comb.CombDirection = THOST_FTDC_CMDR_Comb;
    SEND(CombActionInsert, comb);
    comb.CombDirection = THOST_FTDC_CMDR_UnComb;
    comb.Volume = 1;
    std::strcpy(comb.CombActionRef, "6");
    SEND(CombActionInsert, comb);
    auto qComb = investor<CThostFtdcQryCombActionField>();
    SEND(QryCombAction, qComb);

    auto offset = option<CThostFtdcInputOffsetSettingField>();
    offset.RequestID = 7;
    offset.OffsetType = THOST_FTDC_OT_OPT_OFFSET;
    offset.Volume = offset.IsOffset = 1;
    SEND(OffsetSetting, offset);
    SEND(CancelOffsetSetting, offset);
    auto qOffset = investor<CThostFtdcQryOffsetSettingField>();
    qOffset.OffsetType = offset.OffsetType;
    SEND(QryOffsetSetting, qOffset);
#ifdef GTRADER_CTP_SPD
    auto spread = investor<CThostFtdcInputSpdApplyField>();
    std::strcpy(spread.FirstLegInstrumentID, "TEST99");
    std::strcpy(spread.SecondLegInstrumentID, "TEST98");
    std::strcpy(spread.OrderRef, "8");
    spread.Volume = 1;
    spread.Direction = THOST_FTDC_D_Buy;
    spread.CmbType = THOST_FTDC_ZCECT_SPD;
    SEND(SpdApply, spread);
    auto spdCancel = action<CThostFtdcInputSpdApplyActionField>();
    std::strcpy(spdCancel.OrderRef, "8");
    SEND(SpdApplyAction, spdCancel);
    auto spdQuery = investor<CThostFtdcQrySpdApplyField>();
    SEND(QrySpdApply, spdQuery);
    auto hedge = investor<CThostFtdcInputHedgeCfmField>();
    std::strcpy(hedge.OrderRef, "9");
    std::strcpy(hedge.InstrumentID, "TEST99");
    hedge.Volume = 1;
    hedge.Direction = THOST_FTDC_D_Sell;
    SEND(HedgeCfm, hedge);
    auto hedgeCancel = action<CThostFtdcInputHedgeCfmActionField>();
    std::strcpy(hedgeCancel.OrderRef, "9");
    SEND(HedgeCfmAction, hedgeCancel);
    auto hedgeQuery = investor<CThostFtdcQryHedgeCfmField>();
    SEND(QryHedgeCfm, hedgeQuery);
#endif
    comb.Volume = 1;
    comb.Direction = THOST_FTDC_D_Sell;
    comb.CombDirection = THOST_FTDC_CMDR_Comb;
    std::strcpy(comb.CombActionRef, "10");
    SEND(CombActionInsert, comb);
    auto detail = investor<CThostFtdcQryInvestorPositionCombineDetailField>();
    std::strcpy(detail.CombInstrumentID, "TEST-SPD");
    SEND(QryInvestorPositionCombineDetail, detail);
    auto model = investor<CThostFtdcQryRCAMSInvestorCombPositionField>();
    std::strcpy(model.CombInstrumentID, "TEST-SPD");
    SEND(QryRCAMSInvestorCombPosition, model);
    auto live = investor<CThostFtdcQryOrderField>();
    SEND(QryOrder, live);
  }
#undef SEND
#define RESPONSE(name, type) \
  void OnRsp##name(CThostFtdc##type##Field* r, CThostFtdcRspInfoField* e, int id, bool last) override { \
    check(#name, id, e, last); \
    const bool rejected = id == 2 || id == 3 || id == 5 || id == 18; \
    assert(r && last && bool(e->ErrorID) == rejected); \
  }
  RESPONSE(ExecOrderInsert, InputExecOrder)
  RESPONSE(ExecOrderAction, InputExecOrderAction)
  RESPONSE(QuoteAction, InputQuoteAction)
  RESPONSE(OptionSelfCloseInsert, InputOptionSelfClose)
  RESPONSE(OptionSelfCloseAction, InputOptionSelfCloseAction)
  RESPONSE(CombActionInsert, InputCombAction)
  RESPONSE(OffsetSetting, InputOffsetSetting)
  RESPONSE(CancelOffsetSetting, InputOffsetSetting)
#ifdef GTRADER_CTP_SPD
  RESPONSE(SpdApply, InputSpdApply)
  RESPONSE(SpdApplyAction, InputSpdApplyAction)
  RESPONSE(HedgeCfm, InputHedgeCfm)
  RESPONSE(HedgeCfmAction, InputHedgeCfmAction)
#endif
#undef RESPONSE
  void OnRspQuoteInsert(CThostFtdcInputQuoteField* r, CThostFtdcRspInfoField* e,
                        int id, bool last) override {
    if (id == -2) {
      assert(e && e->ErrorID == 9003 && last);
      return;
    }
    if (id == -3 || id == -4) {
      assert(e && e->ErrorID == 9004 && last);
      return;
    }
    check("QuoteInsert", id, e, last);
    assert(r && last && bool(e->ErrorID) == (id == 11));
  }
  void OnRspQryDepthMarketData(CThostFtdcDepthMarketDataField* r, CThostFtdcRspInfoField* e,
                               int id, bool last) override {
    assert(r && e && !e->ErrorID && last);
    if (id == -5) assert(r->BidPrice1 == 4 && r->AskPrice1 == 5 && r->BidVolume1 == 2 && r->AskVolume1 == 2);
    else assert(id == -6 && !r->BidVolume1 && !r->AskVolume1);
  }
  void fillInquirySlots(int id) {
    auto inquiry = option<CThostFtdcInputForQuoteField>();
    std::strcpy(inquiry.ForQuoteRef, std::to_string(id).c_str());
    assert(api->ReqForQuoteInsert(&inquiry, id) == 0);
  }
  void OnRspForQuoteInsert(CThostFtdcInputForQuoteField*, CThostFtdcRspInfoField* e,
                           int id, bool last) override {
    if (id == 9) {
      check("ForQuoteInsert", id, e, last);
      assert(!e->ErrorID && last);
      return;
    }
    assert(last && id == 10000 + inquiryPushes);
    if (id == 10128) {
      assert(e->ErrorID == 9007); // 128 retained rows, no overwrite or additional push.
      done.set_value();
    } else {
      assert(!e->ErrorID);
      fillInquirySlots(id + 1);
    }
  }
  void OnRspQryExecOrder(CThostFtdcExecOrderField* r, CThostFtdcRspInfoField* e,
                         int id, bool last) override {
    if (id == -1) {
      assert(!r && e->ErrorID == 9001 && last);
      return;
    }
    check("QryExecOrder", id, e, last);
    assert(last);
    if (id == 6) assert(!e->ErrorID && r && r->ExecResult == THOST_FTDC_OER_Canceled && r->Volume == 2);
    else assert(!r && e->ErrorID == (id == 7 ? 0 : 9003));
  }
  void OnRspQryCombAction(CThostFtdcCombActionField* r, CThostFtdcRspInfoField* e,
                          int id, bool last) override {
    check("QryCombAction", id, e, last);
    assert(!e->ErrorID && r && r->ActionStatus == THOST_FTDC_OAS_Accepted);
    assert(r->Volume == (combRows == 0 ? 3 : 1) && last == (++combRows == 2));
  }
#define SNAPSHOT(name, test) \
  void OnRspQry##name(CThostFtdc##name##Field* r, CThostFtdcRspInfoField* e, int id, bool last) override { \
    check("Qry" #name, id, e, last); \
    assert(last && !e->ErrorID && r && (test)); \
  }
  SNAPSHOT(ForQuote, r->ForQuoteStatus == THOST_FTDC_FQST_Accepted)
  SNAPSHOT(Quote, r->QuoteStatus == THOST_FTDC_OST_Canceled && r->AskPrice == 5)
  SNAPSHOT(OptionSelfClose, r->ExecResult == THOST_FTDC_OER_Canceled)
  SNAPSHOT(OffsetSetting, r->ExecResult == THOST_FTDC_OER_Canceled && r->RequestID == 7)
#ifdef GTRADER_CTP_SPD
  SNAPSHOT(SpdApply, r->ApplyStatus == THOST_FTDC_AS2_Canceled)
  SNAPSHOT(HedgeCfm, r->ApplyStatus == THOST_FTDC_AS2_Canceled && !r->DealVolume)
#endif
#undef SNAPSHOT
  void OnRspQryInvestorPositionCombineDetail(CThostFtdcInvestorPositionCombineDetailField* r,
      CThostFtdcRspInfoField* e, int id, bool last) override {
    check("QryInvestorPositionCombineDetail", id, e, last);
    assert(!e->ErrorID && r && r->Margin == DBL_MAX && r->LegMultiple == 1);
    const int leg = r->LegID - 1;
    const int group = r->TradeGroupID - 1;
    assert(leg >= 0 && leg < 2 && group >= 0 && group < 2);
    assert(!std::strcmp(r->InstrumentID, leg == 0 ? "TEST99" : "TEST98"));
    assert(r->Direction == (leg == group ? THOST_FTDC_D_Buy : THOST_FTDC_D_Sell));
    assert(!quantities[group][leg] && r->TotalAmt == (group == 0 ? 2 : 1));
    quantities[group][leg] = r->TotalAmt;
    assert(last == (++legs == 4));
  }
  void OnRspQryRCAMSInvestorCombPosition(CThostFtdcRCAMSInvestorCombPositionField* r,
      CThostFtdcRspInfoField* e, int id, bool last) override {
    check("QryRCAMSInvestorCombPosition", id, e, last);
    assert(!e->ErrorID && r && r->Margin == DBL_MAX && legs == 4);
    const int leg = r->LegID - 1;
    assert(leg >= 0 && leg < 2 && !std::strcmp(r->InstrumentID, leg == 0 ? "TEST99" : "TEST98"));
    assert(r->PosiDirection == THOST_FTDC_PD_Long || r->PosiDirection == THOST_FTDC_PD_Short);
    const int group = leg ^ (r->PosiDirection == THOST_FTDC_PD_Short);
    assert(quantities[group][leg] == r->TotalAmt && r->TotalAmt > 0);
    quantities[group][leg] = 0;
    assert(last == (++models == 4));
  }
  void OnRtnExecOrder(CThostFtdcExecOrderField* r) override {
    assert(r->ExecResult == (pushes ? THOST_FTDC_OER_Canceled : THOST_FTDC_OER_NoExec));
    r->Volume = 0; // The query must still return the retained original quantity.
    ++pushes;
  }
  void OnRtnForQuoteRsp(CThostFtdcForQuoteRspField* r) override {
    if (!inquiryPushes++) assert(!std::strcmp(r->ForQuoteSysID, "2"));
    ++pushes;
  }
  void OnRtnQuote(CThostFtdcQuoteField*) override { ++pushes; }
  void OnRtnCombAction(CThostFtdcCombActionField*) override { ++pushes; }
  void OnRtnOptionSelfClose(CThostFtdcOptionSelfCloseField*) override { ++pushes; }
  void OnRtnOffsetSetting(CThostFtdcOffsetSettingField*) override { ++pushes; }
#ifdef GTRADER_CTP_SPD
  void OnRtnSpdApply(CThostFtdcSpdApplyField*) override { ++pushes; }
  void OnRtnHedgeCfm(CThostFtdcHedgeCfmField*) override { ++pushes; }
#endif
  void OnRtnTrade(CThostFtdcTradeField*) override { assert(false); }
  void OnRtnOrder(CThostFtdcOrderField*) override { assert(false); }
  void OnRspQryOrder(CThostFtdcOrderField* r, CThostFtdcRspInfoField* e, int id, bool last) override {
    check("QryOrder", id, e, last);
    assert(last && !r && !e->ErrorID && combRows == 2 && next == int(expected.size()));
#ifdef GTRADER_CTP_SPD
    assert(pushes == 16);
#else
    assert(pushes == 12);
#endif
    assert(models == 4);
    fillInquirySlots(10001);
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

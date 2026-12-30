#include <ThostFtdcTraderApiEx.h>
#include "ctp_features.inc"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <array>
#include <cassert>
#include <chrono>
#include <cstring>
#include <future>
#include <string>

namespace {
template<class T> T investor() {
  T row{};
  std::strcpy(row.BrokerID, "9999");
  std::strcpy(row.InvestorID, "10");
  return row;
}

struct PortfolioClient : CThostFtdcTraderSpiEx {
  CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi();
  std::promise<void> done;

  void OnFrontConnected() override {
    CThostFtdcReqUserLoginField r{};
    std::strcpy(r.BrokerID, "9999");
    std::strcpy(r.UserID, "10");
    assert(api->ReqUserLogin(&r, 1) == 0);
  }
  void insert(bool sell) {
    auto o = investor<CThostFtdcInputOrderField>();
    std::strcpy(o.InstrumentID, "TEST99");
    std::strcpy(o.OrderRef, sell ? "000043" : "000042");
    o.Direction = sell ? THOST_FTDC_D_Sell : THOST_FTDC_D_Buy;
    o.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
    o.CombHedgeFlag[0] = THOST_FTDC_HF_Speculation;
    o.OrderPriceType = THOST_FTDC_OPT_LimitPrice;
    o.LimitPrice = sell ? 105 : 100;
    o.VolumeTotalOriginal = sell ? 1 : 3;
    o.TimeCondition = THOST_FTDC_TC_GFD;
    o.VolumeCondition = THOST_FTDC_VC_AV;
    o.MinVolume = 1;
    o.ContingentCondition = THOST_FTDC_CC_Immediately;
    o.ForceCloseReason = THOST_FTDC_FCC_NotForceClose;
    assert(api->ReqOrderInsert(&o, sell ? 4 : 3) == 0);
  }
};

struct Client final : PortfolioClient {
  int accounts{}, fills{}, positionPushes{}, queried{}, details{};
  bool logged{}, accountQueried{};
  std::array<std::string, 2> tradeIDs{};
  std::array<CThostFtdcInvestorPositionField, 2> latest{};
  CThostFtdcTradingAccountField funds{};

  void OnRspUserLogin(CThostFtdcRspUserLoginField* r, CThostFtdcRspInfoField* e,
                      int id, bool last) override {
    assert(r && e && !e->ErrorID && id == 1 && last);
    logged = true;
    auto query = investor<CThostFtdcQryInvestorPositionField>();
    assert(api->ReqQryInvestorPosition(&query, 2) == 0);
  }
  void OnRtnTrade(CThostFtdcTradeField* r) override {
    assert(r && fills < 2 && r->Volume == 1 && r->TradeID[0]);
    assert(accounts == (fills ? 4 : 2));
    assert(r->Direction == (fills ? THOST_FTDC_D_Sell : THOST_FTDC_D_Buy));
    assert(r->Price == (fills ? 105 : 100));
    tradeIDs[fills++] = r->TradeID;
    r->TradeID[0] = 0;
  }
  void OnRtnTradingAccount(CThostFtdcTradingAccountField* r) override {
    assert(logged && r && !std::strcmp(r->AccountID, "10") && !std::strcmp(r->CurrencyID, "CNY"));
    // Login, buy accepted, buy filled, sell accepted, sell filled.
    const int frozen[] = {0, 3, 2, 3, 2};
    assert(accounts < 5 && fills == accounts / 2);
    assert(r->FrozenMargin == frozen[accounts] * 1000 && r->FrozenCommission == frozen[accounts]);
    assert(r->CurrMargin == fills * 1000 && r->Commission == fills);
    assert(r->PositionProfit == (fills == 2 ? 5 : 0));
    assert(r->Balance == 1000000 + r->PositionProfit - r->Commission);
    assert(r->Available == r->Balance - r->CurrMargin - r->FrozenMargin - r->FrozenCommission);
    if (accounts == 2) assert(r->Available == 996997 && r->Balance == 999999);
    if (accounts == 4) assert(r->Balance == 1000003 && positionPushes == 1);
    ++accounts;
    funds = *r;
    r->Balance = -1;
    r->AccountID[0] = 0;
  }
  void OnRtnInvestorPosition(CThostFtdcInvestorPositionField* r) override {
    assert(r && !std::strcmp(r->InstrumentID, "TEST99") && r->Position == 1);
    const bool sell = r->PosiDirection == THOST_FTDC_PD_Short;
    assert(sell || r->PosiDirection == THOST_FTDC_PD_Long);
    assert(accounts == (positionPushes ? 5 : 3));
    assert(r->PositionProfit == (positionPushes && !sell ? 5 : 0));
    assert(r->UseMargin == 1000);
    latest[sell] = *r;
    r->Position = -1;
    r->InstrumentID[0] = 0;
    if (++positionPushes == 1) {
      assert(!sell);
      insert(true);
    } else if (positionPushes == 3) {
      assert(latest[0].PositionProfit == 5 && latest[1].Position == 1);
      auto a = investor<CThostFtdcQryTradingAccountField>();
      auto p = investor<CThostFtdcQryInvestorPositionField>();
      auto d = investor<CThostFtdcQryInvestorPositionDetailField>();
      assert(api->ReqQryTradingAccount(&a, 5) == 0);
      assert(api->ReqQryInvestorPosition(&p, 6) == 0);
      assert(api->ReqQryInvestorPositionDetail(&d, 7) == 0);
    } else assert(positionPushes == 2);
  }
  void OnRspQryTradingAccount(CThostFtdcTradingAccountField* r, CThostFtdcRspInfoField* e,
                              int id, bool last) override {
    assert(id == 5 && last && e && !e->ErrorID && r && !accountQueried);
    assert(!std::strcmp(r->AccountID, funds.AccountID) && !std::strcmp(r->CurrencyID, funds.CurrencyID));
    assert(r->Balance == funds.Balance && r->Available == funds.Available);
    assert(r->Commission == funds.Commission && r->FrozenCommission == funds.FrozenCommission);
    assert(r->CurrMargin == funds.CurrMargin && r->FrozenMargin == funds.FrozenMargin);
    assert(r->PositionProfit == funds.PositionProfit);
    accountQueried = true;
  }
  void OnRspQryInvestorPosition(CThostFtdcInvestorPositionField* r, CThostFtdcRspInfoField* e,
                                int id, bool last) override {
    assert(e && !e->ErrorID);
    if (id == 2) {
      assert(!r && last && accounts == 1 && !positionPushes);
      insert(false);
      return;
    }
    assert(id == 6 && r && accountQueried);
    const bool sell = r->PosiDirection == THOST_FTDC_PD_Short;
    const auto& p = latest[sell];
    assert(r->PosiDirection == p.PosiDirection && !std::strcmp(r->InstrumentID, p.InstrumentID));
    assert(r->Position == p.Position && r->PositionProfit == p.PositionProfit && r->UseMargin == p.UseMargin);
    assert(!(queried & (1 << sell)));
    queried |= 1 << sell;
    assert(last == (queried == 3));
  }
  void OnRspQryInvestorPositionDetail(CThostFtdcInvestorPositionDetailField* r,
                                     CThostFtdcRspInfoField* e, int id, bool last) override {
    assert(id == 7 && r && e && !e->ErrorID && queried == 3);
    const bool sell = r->Direction == THOST_FTDC_D_Sell;
    assert(sell || r->Direction == THOST_FTDC_D_Buy);
    const auto& p = latest[sell];
    assert(!std::strcmp(r->InstrumentID, p.InstrumentID) && tradeIDs[sell] == r->TradeID);
    assert(r->Volume == p.Position && r->OpenPrice == (sell ? 105 : 100));
    assert(r->Margin == p.UseMargin && r->PositionProfitByTrade == p.PositionProfit);
    assert(!(details & (1 << sell)));
    details |= 1 << sell;
    assert(last == (details == 3));
    if (last) done.set_value();
  }
};

// Subscriptions govern delivery only. The partial fill and reservation remain queryable.
struct Unsubscribed final : PortfolioClient {
  void OnRspUserLogin(CThostFtdcRspUserLoginField* row, CThostFtdcRspInfoField* e,
                      int, bool last) override {
    assert(row && e && !e->ErrorID && last);
    insert(false);
    auto r = investor<CThostFtdcQryTradingAccountField>();
    assert(api->ReqQryTradingAccount(&r, 4) == 0);
  }
#ifdef GTRADER_CTP_SEQUENCE
  void OnRtnPrivateSeqNo(int) override { assert(false); }
#endif
  void OnRtnTradingNotice(CThostFtdcTradingNoticeInfoField*) override { assert(false); }
  void OnRtnOrder(CThostFtdcOrderField*) override { assert(false); }
  void OnRtnTrade(CThostFtdcTradeField*) override { assert(false); }
  void OnRtnTradingAccount(CThostFtdcTradingAccountField*) override { assert(false); }
  void OnRtnInvestorPosition(CThostFtdcInvestorPositionField*) override { assert(false); }
  void OnRspQryTradingAccount(CThostFtdcTradingAccountField* r, CThostFtdcRspInfoField* e,
                              int id, bool last) override {
    assert(r && id == 4 && e && !e->ErrorID && last && r->Balance == 999999);
    assert(r->CurrMargin == 1000 && r->FrozenMargin == 2000 && r->Available == 996997);
    done.set_value();
  }
};

void verifyUnsubscribed(bool explicitNone) {
  Unsubscribed read;
  auto ready = read.done.get_future();
  char address[] = "sim://partial";
  read.api->RegisterSpi(&read);
  read.api->RegisterFront(address);
  if (explicitNone) read.api->SubscribePrivateTopic(THOST_TERT_NONE);
  read.api->Init();
  assert(ready.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  read.api->RegisterSpi(nullptr);
  read.api->Release();
}
} // namespace

int main() {
  verifyUnsubscribed(false);
  verifyUnsubscribed(true);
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

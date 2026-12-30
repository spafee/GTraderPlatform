// Ordinary CTP request/SPI calls after selecting the isolated test front.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "uat_session.hpp"
#include "ctp_features.inc"
#include <algorithm>
#include <cstdlib>
#include <cassert>
#include <chrono>
#include <cstring>
#include <future>
using namespace std::chrono_literals;
namespace uat {
struct Client final : CThostFtdcTraderSpi {
  CThostFtdcTraderApi* api;
  bool tap;
  std::promise<void> done;
  int rejected{}, events{};
  CThostFtdcOrderField rows[2]{};
  Client(CThostFtdcTraderApi* a,bool t):api(a),tap(t) {}
  template<class T> T request() {
    T r{};
    std::strcpy(r.BrokerID,"9999");
    std::strcpy(r.InvestorID,"invest");
    std::strcpy(r.ExchangeID,tap?"CME":"SHFE");
    std::strcpy(r.InstrumentID,tap?"ES2412":"rb2501");
    return r;
  }
#ifdef GTRADER_CTP_SEQUENCE
  int sequence{};
  void OnRtnPrivateSeqNo(int n) override {
    assert(n==sequence+1 && sequence==events);
    sequence=n;
  }
#endif
  void OnFrontConnected() override {
    auto blocked=request<CThostFtdcInputOrderField>();
    assert(api->ReqOrderInsert(&blocked,99)==0);
    CThostFtdcReqUserLoginField l{};
    std::strcpy(l.BrokerID,"9999");
    std::strcpy(l.UserID,"wrong");
    assert(api->ReqUserLogin(&l,98)==0);
    std::strcpy(l.UserID,"user");
    assert(api->ReqUserLogin(&l,1)==0);
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* l,CThostFtdcRspInfoField* e,int id,bool last) override {
    if (id==98) {
      assert(last && e->ErrorID && !l && !*api->GetTradingDay() && rejected==1);
      return;
    }
    assert(rejected==1);
    rejected=0;
    assert(id==1 && last && l && !e->ErrorID && !std::strcmp(l->TradingDay,api->GetTradingDay()));
    CThostFtdcSettlementInfoConfirmField settle{};
    assert(api->ReqSettlementInfoConfirm(&settle,2)==-4);
    auto r=request<CThostFtdcInputOrderField>();
    std::strcpy(r.OrderRef,"000042");
    r.Direction=THOST_FTDC_D_Buy;
    r.CombOffsetFlag[0]=THOST_FTDC_OF_Open;
    r.CombHedgeFlag[0]=THOST_FTDC_HF_Speculation;
    r.OrderPriceType=THOST_FTDC_OPT_LimitPrice;
    r.TimeCondition=THOST_FTDC_TC_GFD;
    r.VolumeCondition=THOST_FTDC_VC_AV;
    r.ContingentCondition=THOST_FTDC_CC_Immediately;
    r.ForceCloseReason=THOST_FTDC_FCC_NotForceClose;
    r.MinVolume=1;
    r.LimitPrice=tap?25:20;
    r.VolumeTotalOriginal=2;
    assert(api->ReqOrderInsert(&r,3)==0);
    r.VolumeTotalOriginal=1;
    assert(api->ReqOrderInsert(&r,4)==0);
    assert(api->ReqOrderInsert(&r,5)==0);
  }
  void OnRspOrderInsert(CThostFtdcInputOrderField*,CThostFtdcRspInfoField* e,int id,bool last) override {
    if (id==99) {
      assert(last && e->ErrorID && !*api->GetTradingDay() && !rejected);
      ++rejected;
      return;
    }
    assert(last && e->ErrorID && id==(rejected?5:3));
    ++rejected;
  }
  void OnRspOrderAction(CThostFtdcInputOrderActionField*,CThostFtdcRspInfoField* e,int id,bool last) override {
    assert(last && e->ErrorID && id==6 && rejected==2);
    ++rejected;
  }
  void OnRtnTrade(CThostFtdcTradeField*) override { std::abort(); }
  void OnRtnOrder(CThostFtdcOrderField* o) override {
    assert(o && events<2 && !std::strcmp(o->OrderRef,"000042") && o->OrderSysID[0] &&
           o->VolumeTotalOriginal==1 && !o->VolumeTraded && o->LimitPrice==(tap?25:20) &&
           o->Direction==THOST_FTDC_D_Buy && !std::strcmp(o->InstrumentID,tap?"ES2412":"rb2501"));
    rows[events++]=*o;
    if (events==1) {
      assert(o->OrderStatus==THOST_FTDC_OST_NoTradeQueueing && rejected==1);
      auto r=request<CThostFtdcInputOrderActionField>();
      r.FrontID=o->FrontID;
      r.SessionID=o->SessionID;
      r.ActionFlag=THOST_FTDC_AF_Delete;
      std::strcpy(r.OrderRef,o->OrderRef);
      std::strcpy(r.OrderSysID,"OTHER");
      assert(api->ReqOrderAction(&r,6)==0);
      std::strcpy(r.OrderSysID,o->OrderSysID);
      assert(api->ReqOrderAction(&r,7)==0);
      o->OrderSysID[0]=0; // The application must not own the platform record.
    } else {
      assert(o->OrderStatus==THOST_FTDC_OST_Canceled && rejected==3 &&
             !std::strcmp(o->OrderSysID,rows[0].OrderSysID));
      auto q=request<CThostFtdcQryOrderField>();
      std::strcpy(q.OrderSysID,o->OrderSysID);
      assert(api->ReqQryOrder(&q,8)==0);
    }
  }
  void OnRspQryOrder(CThostFtdcOrderField* o,CThostFtdcRspInfoField* e,int id,bool last) override {
    assert(last && id==8 && o && !e->ErrorID && !std::strcmp(o->OrderSysID,rows[1].OrderSysID) &&
           !std::strcmp(o->OrderRef,rows[1].OrderRef) && o->OrderStatus==THOST_FTDC_OST_Canceled &&
           !o->VolumeTraded);
    done.set_value();
  }
};
void exercise(Front& front,bool tap,CThostFtdcOrderField (&rows)[2]) {
  auto* api=createTrader(front);
  Client c(api,tap);
  auto result=c.done.get_future();
  api->RegisterSpi(&c);
  api->SubscribePrivateTopic(THOST_TERT_QUICK);
  char url[]="sim://uat";
  api->RegisterFront(url);
  api->Init();
  assert(result.wait_for(15s)==std::future_status::ready);
  api->Release();
  assert(c.events==2 && c.rejected==3);
#ifdef GTRADER_CTP_SEQUENCE
  assert(c.sequence==2);
#endif
  std::copy_n(c.rows,2,rows);
}
}

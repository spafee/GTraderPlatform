#include "interactive.hpp"
#include <chrono>
#include <cstring>
#include <future>
#include <iostream>
#include <memory>
#include <string>

namespace uat {
namespace {
using Order=CThostFtdcOrderField;
struct DeskSpi final : CThostFtdcTraderSpi {
  std::promise<bool> ready;
  std::promise<Order> working,canceled,queried;
  CThostFtdcTraderApi& api;
  explicit DeskSpi(CThostFtdcTraderApi& a):api(a) {}
  void OnFrontConnected() override {
    CThostFtdcReqUserLoginField login{};
    std::strcpy(login.BrokerID,"9999");
    std::strcpy(login.UserID,"user");
    if (api.ReqUserLogin(&login,1)) ready.set_value(false);
  }
  void OnRspUserLogin(CThostFtdcRspUserLoginField* l,CThostFtdcRspInfoField* e,int id,bool last) override {
    ready.set_value(l && e && !e->ErrorID && id==1 && last && !std::strcmp(l->TradingDay,api.GetTradingDay()));
  }
  void OnRtnOrder(Order* row) override {
    if (!row) return;
    if (row->OrderStatus==THOST_FTDC_OST_NoTradeQueueing) working.set_value(*row);
    else if (row->OrderStatus==THOST_FTDC_OST_Canceled) canceled.set_value(*row);
  }
  void OnRspQryOrder(Order* row,CThostFtdcRspInfoField* e,int id,bool last) override {
    if (row && e && !e->ErrorID && id==4 && last) queried.set_value(*row);
  }
};
template<class T> T request(bool tap) {
  T r{};
  std::strcpy(r.BrokerID,"9999");
  std::strcpy(r.InvestorID,"invest");
  std::strcpy(r.ExchangeID,tap?"CME":"SHFE");
  std::strcpy(r.InstrumentID,tap?"ES2412":"rb2501");
  return r;
}
template<class T> bool receive(std::promise<T>& reply,T& value) {
  auto result=reply.get_future();
  if (result.wait_for(std::chrono::seconds(8))!=std::future_status::ready) return false;
  value=result.get();
  return true;
}
}
bool interactive(Front& front,bool tap,Order (&rows)[2],const ShowWorking& show,bool missing) {
  auto* raw=createTrader(front);
  DeskSpi spi(*raw);
  const auto release=[](auto* p){ p->Release(); };
  std::unique_ptr<CThostFtdcTraderApi,decltype(release)> api(raw,release);
  api->RegisterSpi(&spi);
  api->SubscribePrivateTopic(THOST_TERT_QUICK);
  char url[]="sim://uat";
  api->RegisterFront(url);
  api->Init();
  bool ready=false;
  if (!receive(spi.ready,ready) || !ready) return false;
  if (missing) {
    std::cout<<"BLOCKED"<<std::endl;
    return false;
  }
  const auto insert=request<CThostFtdcInputOrderField>(tap);
  std::cout<<"READY "<<insert.InstrumentID<<std::endl;
  std::string command;
  if (!std::getline(std::cin,command) ||
      command!=std::string("BUY ")+insert.InstrumentID+" 000042 1 100") return false;
  auto r=insert;
  std::strcpy(r.OrderRef,"000042");
  r.Direction=THOST_FTDC_D_Buy;
  r.CombOffsetFlag[0]=THOST_FTDC_OF_Open;
  r.CombHedgeFlag[0]=THOST_FTDC_HF_Speculation;
  r.OrderPriceType=THOST_FTDC_OPT_LimitPrice;
  r.TimeCondition=THOST_FTDC_TC_GFD;
  r.VolumeCondition=THOST_FTDC_VC_AV;
  r.ContingentCondition=THOST_FTDC_CC_Immediately;
  r.ForceCloseReason=THOST_FTDC_FCC_NotForceClose;
  r.MinVolume=r.VolumeTotalOriginal=1;
  r.LimitPrice=tap?25:20;
  auto& o=rows[0];
  if (api->ReqOrderInsert(&r,2) || !receive(spi.working,o) || o.VolumeTraded ||
      std::strcmp(o.OrderRef,r.OrderRef) || !o.OrderSysID[0]) return false;
  show(o);
  if (!std::getline(std::cin,command) ||
      command!=std::string("CANCEL ")+o.OrderRef+" "+o.OrderSysID) return false;
  auto a=request<CThostFtdcInputOrderActionField>(tap);
  a.FrontID=o.FrontID;
  a.SessionID=o.SessionID;
  a.ActionFlag=THOST_FTDC_AF_Delete;
  std::strcpy(a.OrderRef,o.OrderRef);
  std::strcpy(a.OrderSysID,o.OrderSysID);
  if (api->ReqOrderAction(&a,3) || !receive(spi.canceled,rows[1])) return false;
  auto q=request<CThostFtdcQryOrderField>(tap);
  std::strcpy(q.OrderSysID,o.OrderSysID);
  Order check{};
  return !api->ReqQryOrder(&q,4) && receive(spi.queried,check) &&
         check.OrderStatus==THOST_FTDC_OST_Canceled && !check.VolumeTraded &&
         !std::strcmp(check.OrderSysID,o.OrderSysID) && !std::strcmp(check.OrderRef,o.OrderRef);
}
}

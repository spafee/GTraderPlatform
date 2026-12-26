#pragma once
using namespace ITapTrade;
struct Fixture {
  TapOrderV1 adapter;
  TapAPIOrderInfo r{};
  TapAPIFillInfo t{};
  void start(const MemoryScopeV1& s,const Fact& f) {
    auto x=adapter.submit(s,f,0.25,"A","CME","ES","2412","client-1");
    assert(x && x->OrderQty==4 && x->OrderPrice==f.plan.limit_price_ticks*0.25 &&
           x->OrderSide==TAPI_SIDE_BUY && x->OrderType==TAPI_ORDER_TYPE_LIMIT &&
           x->AddOneIsValid==APIYNFLAG_NO);
    auto common=[&](auto& row) {
      assert(put(row.AccountNo,"A") && put(row.ExchangeNo,"CME") &&
             put(row.CommodityNo,"ES") && put(row.ContractNo,"2412") &&
             put(row.OrderNo," 001"));
      row.CommodityType=TAPI_COMMODITY_TYPE_FUTURES;
      row.ServerFlag='S';
      row.PositionEffect=TAPI_PositionEffect_OPEN;
    };
    common(r);
    common(t);
    assert(put(r.RefString,"client-1") && put(t.MatchNo,"000123"));
    r.OrderSide=t.MatchSide=TAPI_SIDE_BUY;
    r.OrderQty=4;
    r.OrderPrice=x->OrderPrice;
    r.HedgeFlag=TAPI_HEDGEFLAG_T;
    r.OrderState=TAPI_ORDER_STATE_QUEUED;
    t.MatchQty=1;
    t.MatchPrice=99*0.25;
    t.IsDeleted=t.IsAddOne=APIYNFLAG_NO;
  }
  void cancel(const Fact& f) {
    auto x=adapter.cancel(f);
    assert(x && x->ServerFlag=='S' && read(x->OrderNo)==" 001");
    r.OrderState=TAPI_ORDER_STATE_LEFTDELETED;
    r.OrderMatchQty=1;
  }
  void missing() { r.OrderState=TAPI_ORDER_STATE_FINISHED; r.OrderMatchQty=4; }
  void off_tick() { t.MatchPrice+=0.01; }
  void conflict() { t.MatchQty=2; }
  void foreign() { assert(put(r.AccountNo,"B")); }
  void reject() {
    r.OrderState=TAPI_ORDER_STATE_FAIL;
    r.ErrorCode=1;
  }
};

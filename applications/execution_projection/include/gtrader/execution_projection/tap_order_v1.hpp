#pragma once
#include <gtrader/execution_projection/offline_order_v1.hpp>
#include <cstring>
#include <iTapTradeAPIDataType.h>
#include <optional>

namespace gtrader::execution_projection::offline {
class TapOrderV1 final:private OfflineOrderV1 {
  ITapTrade::TapAPINewOrder input_{};
  char server_{};
  template<class T> bool matches(const T& r) const {
    return ready() && read(r.AccountNo)==read(input_.AccountNo) &&
        read(r.ExchangeNo)==read(input_.ExchangeNo) && r.CommodityType==input_.CommodityType &&
        read(r.CommodityNo)==read(input_.CommodityNo) && read(r.ContractNo)==read(input_.ContractNo) &&
        r.PositionEffect==input_.PositionEffect && r.ServerFlag &&
        (!server_ || r.ServerFlag==server_);
  }
public:
  using OfflineOrderV1::freeze;
  using OfflineOrderV1::frozen;
  std::optional<ITapTrade::TapAPINewOrder> submit(const MemoryScopeV1& s,const Fact& f,
      double tick,Text account,Text exchange,Text commodity,Text contract,Text ref) {
    using namespace ITapTrade;
    auto& x=input_;
    if (!begin(s,f,tick) || !put(x.AccountNo,account) || !put(x.ExchangeNo,exchange) ||
        !put(x.CommodityNo,commodity) || !put(x.ContractNo,contract) || !put(x.RefString,ref)) {
      freeze();
      return {};
    }
    x.CommodityType=TAPI_COMMODITY_TYPE_FUTURES;
    x.OrderType=TAPI_ORDER_TYPE_LIMIT;
    x.OrderSource=TAPI_ORDER_SOURCE_PROGRAM;
    x.TimeInForce=TAPI_ORDER_TIMEINFORCE_GFD;
    x.OrderSide=buy() ? TAPI_SIDE_BUY : TAPI_SIDE_SELL;
    x.PositionEffect=TAPI_PositionEffect_OPEN;
    x.HedgeFlag=TAPI_HEDGEFLAG_T;
    x.AddOneIsValid=APIYNFLAG_NO;
    x.OrderPrice=limit();
    x.OrderQty=static_cast<TAPIUINT32>(f.lots);
    return x;
  }
  std::optional<ITapTrade::TapAPIOrderCancelReq> cancel(const Fact& f) {
    ITapTrade::TapAPIOrderCancelReq x{};
    if (!request_cancel(f) || !put(x.OrderNo,read(system_)) ||
        !put(x.RefString,read(input_.RefString))) {
      freeze();
      return {};
    }
    x.ServerFlag=server_;
    return x;
  }
  Update order(const ITapTrade::TapAPIOrderInfo& r,Stamp stamp) {
    using namespace ITapTrade;
    if (!matches(r) || read(r.RefString)!=read(input_.RefString) ||
        r.OrderSide!=input_.OrderSide || r.OrderPrice!=limit() || r.OrderQty!=input_.OrderQty ||
        r.HedgeFlag!=input_.HedgeFlag || r.OrderMatchQty>r.OrderQty) return freeze();
    if (r.OrderState==TAPI_ORDER_STATE_FAIL && r.ErrorCode && !r.OrderMatchQty)
      return reject(stamp);
    if (r.ErrorCode) return freeze();
    if (r.OrderState==TAPI_ORDER_STATE_SUBMIT || r.OrderState==TAPI_ORDER_STATE_ACCEPT)
      return {Result::Pending};
    if (r.OrderState==TAPI_ORDER_STATE_CANCELING && cancelling(read(r.OrderNo)))
      return {Result::Pending};
    if (r.OrderState==TAPI_ORDER_STATE_CANCELED || r.OrderState==TAPI_ORDER_STATE_LEFTDELETED)
      return cancelled(read(r.OrderNo),r.OrderMatchQty,stamp);
    if ((r.OrderState==TAPI_ORDER_STATE_QUEUED && !r.OrderMatchQty) ||
        (r.OrderState==TAPI_ORDER_STATE_PARTFINISHED && r.OrderMatchQty && r.OrderMatchQty<r.OrderQty) ||
        (r.OrderState==TAPI_ORDER_STATE_FINISHED && r.OrderMatchQty==r.OrderQty)) {
      server_=r.ServerFlag;
      return working(read(r.OrderNo),r.OrderMatchQty,stamp);
    }
    return freeze();
  }
  Update trade(const ITapTrade::TapAPIFillInfo& r,Stamp stamp) {
    if (!matches(r) || r.MatchSide!=input_.OrderSide || r.IsDeleted!=ITapTrade::APIYNFLAG_NO ||
        r.IsAddOne!=ITapTrade::APIYNFLAG_NO) return freeze();
    return fill(read(r.OrderNo),read(r.MatchNo),r.MatchQty,r.MatchPrice,stamp);
  }
};
}

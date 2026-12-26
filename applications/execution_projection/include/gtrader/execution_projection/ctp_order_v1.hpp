#pragma once
#include <gtrader/execution_projection/offline_order_v1.hpp>
#include <ThostFtdcUserApiStruct.h>
#include <charconv>
#include <optional>

namespace gtrader::execution_projection::offline {
class CtpOrderV1 final:private OfflineOrderV1 {
  CThostFtdcInputOrderField input_{};
  int front_{},session_{};
  template<class T> bool matches(const T& r) const {
    char day[21]{};
    std::to_chars(day,day+20,scope_.trading_day);
    return ready() && read(r.TradingDay)==read(day) &&
        read(r.BrokerID)==read(input_.BrokerID) && read(r.InvestorID)==read(input_.InvestorID) &&
        read(r.ExchangeID)==read(input_.ExchangeID) && read(r.InstrumentID)==read(input_.InstrumentID) &&
        read(r.OrderRef)==read(input_.OrderRef) && r.Direction==input_.Direction;
  }
public:
  using OfflineOrderV1::freeze;
  using OfflineOrderV1::frozen;
  std::optional<CThostFtdcInputOrderField> submit(const MemoryScopeV1& s,const Fact& f,
      double tick,Text broker,Text investor,Text exchange,Text instrument,Text ref,int front,int session) {
    auto& x=input_;
    if (!begin(s,f,tick) || !front || !session || ref.size()>12 ||
        ref.find_first_not_of("0123456789")!=Text::npos ||
        !put(x.BrokerID,broker) || !put(x.InvestorID,investor) ||
        !put(x.ExchangeID,exchange) || !put(x.InstrumentID,instrument) || !put(x.OrderRef,ref)) {
      freeze();
      return {};
    }
    front_=front;
    session_=session;
    x.OrderPriceType=THOST_FTDC_OPT_LimitPrice;
    x.Direction=buy() ? THOST_FTDC_D_Buy : THOST_FTDC_D_Sell;
    x.CombOffsetFlag[0]=THOST_FTDC_OF_Open;
    x.CombHedgeFlag[0]=THOST_FTDC_HF_Speculation;
    x.LimitPrice=limit();
    x.VolumeTotalOriginal=static_cast<int>(f.lots);
    x.TimeCondition=THOST_FTDC_TC_GFD;
    x.VolumeCondition=THOST_FTDC_VC_AV;
    x.MinVolume=1;
    x.ContingentCondition=THOST_FTDC_CC_Immediately;
    x.ForceCloseReason=THOST_FTDC_FCC_NotForceClose;
    return x;
  }
  std::optional<CThostFtdcInputOrderActionField> cancel(const Fact& f) {
    CThostFtdcInputOrderActionField x{};
    if (!request_cancel(f) || !put(x.BrokerID,read(input_.BrokerID)) ||
        !put(x.InvestorID,read(input_.InvestorID)) || !put(x.ExchangeID,read(input_.ExchangeID)) ||
        !put(x.InstrumentID,read(input_.InstrumentID)) || !put(x.OrderRef,read(input_.OrderRef)) ||
        !put(x.OrderSysID,read(system_))) {
      freeze();
      return {};
    }
    x.FrontID=front_;
    x.SessionID=session_;
    x.ActionFlag=THOST_FTDC_AF_Delete;
    return x;
  }
  Update order(const CThostFtdcOrderField& r,Stamp stamp) {
    if (!matches(r) || r.FrontID!=front_ || r.SessionID!=session_ ||
        r.VolumeTotalOriginal!=input_.VolumeTotalOriginal || r.LimitPrice!=limit() ||
        r.CombOffsetFlag[0]!=THOST_FTDC_OF_Open || r.CombHedgeFlag[0]!=THOST_FTDC_HF_Speculation ||
        r.VolumeTraded<0 || r.VolumeTraded>r.VolumeTotalOriginal) return freeze();
    if (r.OrderSubmitStatus==THOST_FTDC_OSS_InsertRejected && !r.VolumeTraded &&
        r.OrderStatus==THOST_FTDC_OST_Canceled) return reject(stamp);
    if (r.OrderSubmitStatus==THOST_FTDC_OSS_InsertSubmitted) return {Result::Pending};
    if (r.OrderSubmitStatus==THOST_FTDC_OSS_CancelSubmitted && cancelling(read(r.OrderSysID)))
      return {Result::Pending};
    if (r.OrderSubmitStatus!=THOST_FTDC_OSS_Accepted) return freeze();
    if (r.OrderStatus==THOST_FTDC_OST_Canceled)
      return cancelled(read(r.OrderSysID),r.VolumeTraded,stamp);
    if ((r.OrderStatus==THOST_FTDC_OST_NoTradeQueueing && !r.VolumeTraded) ||
        (r.OrderStatus==THOST_FTDC_OST_PartTradedQueueing && r.VolumeTraded>0 &&
         r.VolumeTraded<r.VolumeTotalOriginal) ||
        (r.OrderStatus==THOST_FTDC_OST_AllTraded && r.VolumeTraded==r.VolumeTotalOriginal))
      return working(read(r.OrderSysID),r.VolumeTraded,stamp);
    return freeze();
  }
  Update trade(const CThostFtdcTradeField& r,Stamp stamp) {
    if (!matches(r) || r.OffsetFlag!=THOST_FTDC_OF_Open ||
        r.HedgeFlag!=THOST_FTDC_HF_Speculation || r.Volume<=0) return freeze();
    return fill(read(r.OrderSysID),read(r.TradeID),r.Volume,r.Price,stamp);
  }
};
}

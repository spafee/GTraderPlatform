#pragma once
#include <gtrader/execution_projection/ibkr_protocol_v1.hpp>
#include <memory>
#include <vector>
#include <Contract.h>
#include <Execution.h>
#include <Order.h>
#include <TickAttribBidAsk.h>

namespace gtrader::execution_projection::counter {

// Optional boundary with the TWS C++ SDK value types. No EClient instance.
// Decimal is opaque BID64. A caller supplies the exact quantity converter
// from its pinned SDK, including invalid/overflow/fractional checks.
struct IbkrTwsV1 {
  using P=IbkrProtocol;
  using Whole=std::optional<U>(*)(::Decimal);
  using Encode=std::optional<::Decimal>(*)(U);

  static std::optional<P::Contract> contract(const ::Contract& c) {
    if (c.conId<=0 || c.conId>INT32_MAX || c.secType!="FUT" || c.comboLegs ||
        c.deltaNeutralContract || c.includeExpired) return {};
    P::Contract r{int(c.conId),Id(c.secType),Id(c.symbol),Id(c.exchange),Id(c.currency),Id(c.localSymbol)};
    if (!r.symbol || !r.exchange || !r.currency || !r.local_symbol) return {};
    return r;
  }
  static ::Contract instrument(const P::Contract& c) {
    ::Contract result;
    result.conId=c.con_id;
    result.secType=c.sec_type.view();
    result.symbol=c.symbol.view();
    result.exchange=c.exchange.view();
    result.currency=c.currency.view();
    result.localSymbol=c.local_symbol.view();
    return result;
  }
  static std::optional<P::NativeInstrument> details(const ::ContractDetails& d,bool tradable) {
    auto c=contract(d.contract);
    auto& value=d.contract.multiplier;
    U n{};
    auto end=value.data()+value.size();
    auto parsed=std::from_chars(value.data(),end,n);
    if (!c || parsed.ec!=std::errc{} || parsed.ptr!=end || !n || n>INT32_MAX) return {};
    return P::NativeInstrument{*c,d.minTick,double(n),tradable};
  }
  // Attach the corresponding openOrder record before interpreting status.
  // Never use the account and contract from another order with the same side.
  static std::optional<P::NativeOrder> order_status(
      const ::Contract& instrument,const ::Order& o,int client,int order_id,std::int64_t perm_id,
      Text status,::Decimal filled,::Decimal remaining,int error,Whole whole) {
    auto c=contract(instrument);
    if (!c || !whole || client<=0 || order_id<=0 || client!=o.clientId || order_id!=o.orderId ||
        (o.permId && o.permId!=perm_id) || o.whatIf || o.parentId || !o.modelCode.empty() ||
        !o.algoStrategy.empty() || !o.hedgeType.empty() || !o.faGroup.empty() ||
        !o.deltaNeutralOrderType.empty() || o.totalQuantity==UNSET_DECIMAL ||
        filled==UNSET_DECIMAL || remaining==UNSET_DECIMAL) return {};
    const auto n=whole(o.totalQuantity),f=whole(filled),r=whole(remaining);
    if (!n || !f || !r) return {};
    return P::NativeOrder{{*c,Id(o.account),Id(o.orderRef),Id(o.action),Id(o.orderType),Id(o.tif),
        client,order_id,*n,o.lmtPrice},Id(status),*f,*r,perm_id,error};
  }
  // Populate a fresh SDK Order for inspection. Never set transmit=true.
  static bool preview(const P::PlaceOrder& input,::Order& o,Encode encode,Whole whole) {
    o.transmit=false;
    if (!encode || !whole || !input.total || !input.order_ref || !input.account ||
        input.order_type.view()!="LMT" || input.tif.view()!="DAY") return false;
    auto decimal_lots=encode(input.total);
    if (!decimal_lots || *decimal_lots==UNSET_DECIMAL || whole(*decimal_lots)!=input.total)
      return false;
    o.clientId=input.client_id;
    o.orderId=input.order_id;
    o.orderRef=input.order_ref.view();
    o.account=input.account.view();
    o.action=input.action.view();
    o.orderType=input.order_type.view();
    o.tif=input.tif.view();
    o.totalQuantity=*decimal_lots;
    o.lmtPrice=input.limit;
    return true;
  }
  static std::optional<P::Depth> bid_ask(int ticker,double bid,double ask,::Decimal bid_lots,
                                        ::Decimal ask_lots,const ::TickAttribBidAsk& a,Whole whole) {
    if (!whole || bid_lots==UNSET_DECIMAL || ask_lots==UNSET_DECIMAL) return {};
    auto b=whole(bid_lots),s=whole(ask_lots);
    if (!b || !s) return {};
    return P::Depth{ticker,bid,ask,*b,*s,a.bidPastLow,a.askPastHigh};
  }
  static std::optional<P::NativeTrade> execution(
      const ::Contract& instrument,const ::Execution& e,Whole whole) {
    auto c=contract(instrument);
    if (!c || !whole || e.shares==UNSET_DECIMAL || e.clientId<=0 || e.clientId>INT32_MAX ||
        e.orderId<=0 || e.orderId>INT32_MAX || !e.modelCode.empty()) return {};
    auto lots=whole(e.shares);
    if (!lots || !*lots || *lots>INT32_MAX) return {};
    return P::NativeTrade{*c,Id(e.acctNumber),Id(e.orderRef),Id(e.execId),Id(e.side),
        Id(e.exchange),int(e.clientId),int(e.orderId),e.permId,*lots,e.price,e.liquidation!=0};
  }
};
}

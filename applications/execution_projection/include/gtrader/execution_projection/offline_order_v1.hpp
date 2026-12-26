#pragma once
#include <gtrader/execution_projection/memory_route_fact_v1.hpp>
#include <algorithm>
#include <cmath>
#include <string_view>

namespace gtrader::execution_projection::offline {
using Text=std::string_view;
using U=std::uint64_t;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;

template<std::size_t N> Text read(const char (&field)[N]) {
  auto end=std::find(field,field+N,'\0');
  return end==field+N ? Text{} : Text(field,end-field);
}
template<std::size_t N> bool put(char (&field)[N],Text value) {
  if (value.empty() || value.size()>=N || value.find('\0')!=Text::npos) return false;
  std::copy(value.begin(),value.end(),field);
  field[value.size()]=0;
  return true;
}

// One owner, one order, one lifetime. Caller provides the independent
// source sequence and event identity only when consuming an emitted fact.
struct Stamp { U sequence,event; };
enum class Result { Emit,Duplicate,Pending,Frozen };
struct Update {
  Result result;
  Fact fact{};
};

class OfflineOrderV1 {
  struct Execution { char id[81]{}; U lots{}; std::int64_t ticks{}; };
  std::array<Execution,32> executions_{};
  std::size_t count_{};
  U last_{},cancel_{},filled_{};
  bool accepted_{},rejected_{},cancelled_{},frozen_{};
  Update emit(Kind kind,Stamp stamp,U lots=0,std::int64_t ticks=0,U execution=0) {
    Fact f{0,kind,order_.plan,order_.quote_sequence,stamp.sequence,stamp.event,execution,
           kind==Kind::Cancelled ? cancel_ : 0,lots,ticks};
    if (stamp.sequence<=last_ || !valid_memory_route_fact_v1(f,scope_,0,stamp.sequence))
      return freeze();
    last_=stamp.sequence;
    return {Result::Emit,f};
  }
protected:
  MemoryScopeV1 scope_{};
  Fact order_{};
  double tick_{};
  char system_[81]{};
  bool begin(const MemoryScopeV1& s,const Fact& f,double tick) {
    if (frozen_ || order_.event_id || !s.account_id || !s.venue_session_id ||
        !s.trading_day || !s.instrument_id || !s.tenant_id || !s.venue_id ||
        f.kind!=Kind::Submit || !valid_memory_route_fact_v1(f,s,0,0) ||
        f.lots>INT32_MAX || !std::isfinite(tick) || tick<=0 ||
        f.plan.limit_price_ticks>1'000'000'000 ||
        !std::isfinite(tick*f.plan.limit_price_ticks)) return false;
    scope_=s;
    order_=f;
    tick_=tick;
    return true;
  }
  bool request_cancel(const Fact& f) {
    if (!ready() || !accepted_ || cancelled_ || cancel_ || filled_==order_.lots ||
        f.kind!=Kind::CancelRequest || f.plan!=order_.plan ||
        f.quote_sequence!=order_.quote_sequence || !valid_memory_route_fact_v1(f,scope_,0,0))
      return false;
    cancel_=f.cancel_request_id;
    return true;
  }
  bool cancelling(Text id) const { return cancel_ && !cancelled_ && id==read(system_); }
  bool ready() const { return order_.event_id && !frozen_; }
  U cancel_id() const { return cancel_; }
  U matched() const { return filled_; }
  Update working(Text id,U cumulative,Stamp stamp) {
    // A cumulative notification cannot create an execution. Require
    // ordered fixtures, including every preceding individual trade.
    if (cumulative!=filled_ || cancelled_) return freeze();
    return accept(id,stamp);
  }
  Update accept(Text id,Stamp stamp) {
    if (!ready() || rejected_ || id.empty()) return freeze();
    if (accepted_) return id==read(system_) ? Update{Result::Duplicate} : freeze();
    if (!put(system_,id)) return freeze();
    accepted_=true;
    return emit(Kind::Accepted,stamp);
  }
  Update reject(Stamp stamp) {
    if (!ready() || accepted_) return freeze();
    if (rejected_) return {Result::Duplicate};
    rejected_=true;
    return emit(Kind::Rejected,stamp);
  }
  Update cancelled(Text id,U cumulative,Stamp stamp) {
    if (!ready() || !cancel_ || read(system_)!=id || cumulative!=filled_ ||
        filled_==order_.lots) return freeze();
    if (cancelled_) return {Result::Duplicate};
    cancelled_=true;
    return emit(Kind::Cancelled,stamp,order_.lots-filled_);
  }
  Update fill(Text id,Text trade,U lots,double price,Stamp stamp) {
    if (!ready() || !accepted_ || id!=read(system_) || trade.empty() || !lots)
      return freeze();
    const double units=price/tick_;
    if (!(units>=0.5 && units<=1'000'000'000.5) ||
        std::abs(units-std::round(units))>0.000001) return freeze();
    return fill_ticks(id,trade,lots,std::llround(units),stamp);
  }
  Update fill_ticks(Text id,Text trade,U lots,std::int64_t ticks,Stamp stamp,U cumulative=0) {
    if (!ready() || !accepted_ || id!=read(system_) || trade.empty() || !lots ||
        ticks<=0 || ticks>1'000'000'000) return freeze();
    // A replayed fill must match the cumulative quantity at the original
    // execution, even if more fills have already arrived for the order.
    U prefix{};
    for (std::size_t i=0;i<count_;++i) {
      const auto& e=executions_[i];
      prefix+=e.lots;
      if (read(e.id)==trade)
        return e.lots==lots && e.ticks==ticks && (!cumulative || cumulative==prefix)
            ? Update{Result::Duplicate} : freeze();
    }
    if (cancelled_ || count_==executions_.size() || lots>order_.lots-filled_ ||
        (cumulative && cumulative!=filled_+lots)) return freeze();
    auto& e=executions_[count_++];
    if (!put(e.id,trade)) return freeze();
    e.lots=lots;
    e.ticks=ticks;
    filled_+=lots;
    // Unique source event IDs double as internal execution IDs in this fixture.
    return emit(Kind::Fill,stamp,lots,ticks,stamp.event);
  }
public:
  OfflineOrderV1()=default;
  OfflineOrderV1(const OfflineOrderV1&)=delete;
  OfflineOrderV1& operator=(const OfflineOrderV1&)=delete;
  Update freeze() { frozen_=true; return {Result::Frozen}; }
  bool frozen() const { return frozen_; }
};
}

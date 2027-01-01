#pragma once

#include <gtrader/trading_sim/preallocated_risk_oms_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include "family_inventory.hpp"
#include <iostream>
#include <map>
#include <utility>
#include <tuple>
#include <vector>

// Private batch owner. No channel, journal, or access to an active partition.
// Identifiers last for the lifetime of this private owner.
namespace family_admission {
using namespace gtrader::trading_sim;
using namespace gtrader::contracts;

struct Instruction {
  U batch{1};
  U max_order{},max_gross{},max_day{};
  U closing{},hedge{},multiplier{},claim{};
  I value{};
  U row, account, trader, venue, instrument, route, counter_version, mandate, revision, fund_version;
  U sell, lots, filled, cancel;
  I ticks, available, margin, fee, filled_margin, filled_fee;
};

// Per account and instrument, including all strategies, both sides and
// historical routes. Count working opens even before caps are configured.
struct QuantityUsage {
  U gross{},day{};
  U denied(const Instruction& x) const {
    if (x.max_order && x.lots>x.max_order) return 4;
    if (x.closing) return 0;
    if (x.max_gross && gross+x.lots>x.max_gross) return 5;
    if (x.max_day && day+x.lots>x.max_day) return 6;
    return 0;
  }
  void reserve(const Instruction& x) {
    if (!x.closing) { gross+=x.lots; day+=x.lots; }
  }
  bool report(const Instruction& x,U prior) {
    const U cancelled=(!x.closing && x.cancel) ? x.lots-x.filled : 0;
    const U reduced=x.closing ? x.filled-prior : cancelled;
    if (gross<reduced || day<cancelled) return false;
    gross-=reduced;
    day-=cancelled;
    return true;
  }
};

inline bool apply_reports(PreallocatedRiskOmsV1& core, const Instruction& x,
                          U id, U token, Side side, bool pending=false, U previous=0) {
  if (x.cancel && core.begin_external_cancel(1,id,id)!=(pending ? CancelRequestStatusV1::Replay : CancelRequestStatusV1::Accepted))
    return false;
  // A fill may arrive while the cancellation is pending.
  if (x.filled>previous) {
    BoundTradeV1 t{};
    auto& r=t.report;
    // Unique per lane, order and cumulative report. Reapply only the delta.
    const U execution=(id<<32)|x.filled;
    r.envelope={execution,1,x.venue,70,execution,x.route,0,1};
    r.execution_id=execution;
    r.order_id=id;
    r.order_revision=1;
    r.account_id=x.account;
    r.venue_session_id=x.counter_version;
    r.venue_id=x.venue;
    r.instrument_id=x.instrument;
    r.side=side;
    r.quantity_lots=x.filled-previous;
    r.price_ticks=x.ticks;
    t.route_plan_id=x.route;
    t.expected_venue_session_id=x.counter_version;
    t.risk_token=token;
    t.reservation_id=id;
    if (core.apply_trade(core.prepare_trade(t))!=TradeApplyStatusV1::Applied ||
        core.prepare_trade(t).status()!=TradeApplyStatusV1::Replay) return false;
  }
  if (x.cancel) {
    ExternalCancelConfirmedV1 c{};
    c.envelope={2*id+1,1,x.venue,70,2*id+1,x.route,0,1};
    c.venue_id=x.venue;
    c.venue_session_id=x.counter_version;
    c.cancel_ack_id=id;
    c.cancel_request_id=id;
    c.account_id=x.account;
    c.order_id=id;
    c.order_revision=1;
    c.reservation_id=id;
    c.instrument_id=x.instrument;
    c.side=side;
    c.cancelled_lots=x.lots-x.filled;
    if (core.apply_external_cancel(c)!=CancelApplyStatusV1::Applied ||
        core.apply_external_cancel(c)!=CancelApplyStatusV1::Replay) return false;
  }
  return true;
}

struct Result {
  U status{},token{},executed{},cancelled{},working{};
  QuantityUsage before{};
  I account{},family{},position{},released{},pnl{};
};

// Each accepted working order retains its original routing and reservation.
// This is local to the simulation. No trading channel can publish these reports.
struct WorkingOrder {
  Instruction order{};
  PreallocatedRiskOmsV1* core{};
  U id{},token{};
  bool pending{};
  QuantityUsage* usage{};
};

inline bool update_working(std::vector<WorkingOrder>& working, U sequence, U& partials,
                           std::map<U,I>& cash,I& family,DayInventory& inventory,bool extended) {
  U serial{},account{},trader{},instrument{},phase{},filled{};
  I margin{},fee{};
  if (!(std::cin>>serial>>account>>trader>>instrument>>phase>>filled>>margin>>fee) ||
      !serial || serial>sequence || (phase<1 || phase>3)) return false;
  auto& entry=working[serial-1];
  auto x=entry.order;
  if (!entry.core || x.account!=account || x.trader!=trader || x.instrument!=instrument ||
      (phase==1 && entry.pending) || (phase==2 && !entry.pending) ||
      filled<x.filled || filled>x.lots || (phase!=3 && filled==x.lots) ||
      (phase==1 && filled!=x.filled) || (phase==3 && filled==x.filled) ||
      margin<x.filled_margin || fee<x.filled_fee || margin>x.margin || fee>x.fee ||
      (filled==x.filled && (margin!=x.filled_margin || fee!=x.filled_fee)) ||
      (filled==x.lots && (margin!=x.margin || fee!=x.fee)) ||
      (filled && !margin && !x.closing)) return false;
  if (phase==3 && filled<x.lots && ++partials>working.size()) return false;
  Result result{};
  {
    gtrader::runtime::HotPathIoScopeV1 guard;
    auto& core=*entry.core;
    if (phase==1) {
      if (core.begin_external_cancel(1,entry.id,entry.id)!=CancelRequestStatusV1::Accepted)
        return false;
      entry.pending=true;
    } else {
      x.cancel=phase==2;
      x.filled=filled;
      x.filled_margin=margin;
      x.filled_fee=fee;
      if (!apply_reports(core,x,entry.id,entry.token,x.sell ? Side::Sell : Side::Buy,
                         entry.pending,entry.order.filled)) return false;
      if (extended && (!inventory.settle(x,x.claim,entry.order.filled,entry.order.filled_margin,
                                         result.released,result.pnl) ||
                       !credit(cash.at(account),result.released) || !credit(family,result.released) ||
                       !credit(cash.at(account),result.pnl) || !credit(family,result.pnl))) return false;
      if (extended && (!entry.usage || !entry.usage->report(x,entry.order.filled))) return false;
      entry.order=x;
      if (phase==2) entry.pending=false;
    }
    const auto view=core.order_view(1,entry.id);
    const auto hold=core.hold_view(1,entry.id);
    if (!view || !hold || hold->cancel_pending!=entry.pending ||
        hold->cancel_confirmed!=(phase==2) || view->executed!=filled ||
        view->external!=(phase==2 ? 0 : x.lots-filled) ||
        hold->lots!=view->external ||
        view->cancelled!=(phase==2 ? x.lots-filled : 0)) return false;
    if (filled==x.lots) entry.core=nullptr;
    if (phase==2) {
      const I release=(x.margin-margin)+(x.fee-fee);
      if (!credit(cash.at(account),release) || !credit(family,release)) return false;
      entry.core=nullptr;
    }
    result.executed=view->executed;
    result.cancelled=view->cancelled;
    result.working=view->external;
    result.position=core.position_lots(1,account,instrument).value_or(0);
    result.account=cash.at(account);
    result.family=family;
  }
  std::cout<<"cancel "<<serial<<' '<<phase<<' '<<account<<' '<<trader<<' '<<instrument
           <<' '<<x.route<<' '<<x.counter_version<<' '<<result.executed<<' '<<result.cancelled
           <<' '<<result.working<<' '<<result.position<<' '<<result.account<<' '<<result.family;
  if (extended) std::cout<<' '<<result.released<<' '<<result.pnl;
  std::cout<<'\n';
  return true;
}

// Reconcile a balanced allocation before allowing the next command.
// The stream contains only the member accounts whose base versions moved.
inline bool allocate(std::map<U,I>& cash,std::map<U,std::pair<I,U>>& opening,I family) {
  struct Update { U account,version; I base,remaining; };
  U count{},before_sum{},after_sum{},last{};
  if (!(std::cin>>count) || !count || count>256) return false;
  std::vector<Update> updates(count);
  for (auto& u:updates) {
    U prior{};
    I before{};
    if (!(std::cin>>u.account>>prior>>before>>u.version>>u.base) ||
        u.account<=last || !prior || u.version<=prior || before<0 || u.base<0 ||
        static_cast<U>(before)>UINT64_MAX-before_sum ||
        static_cast<U>(u.base)>UINT64_MAX-after_sum) return false;
    last=u.account;
    before_sum+=before;
    after_sum+=u.base;
    const auto old=opening.find(u.account);
    if (old!=opening.end() && old->second!=std::pair{before,prior}) return false;
    u.remaining=old==opening.end() ? before : cash.at(u.account);
    if (!credit(u.remaining,u.base-before) || u.remaining<0) return false;
  }
  if (before_sum!=after_sum) return false;
  for (const auto& u:updates) {
    if (opening.size()>=512 && !opening.count(u.account)) return false;
    opening.try_emplace(u.account);
    cash.try_emplace(u.account);
  }
  {
    gtrader::runtime::HotPathIoScopeV1 guard;
    for (const auto& u:updates) {
      opening.at(u.account)={u.base,u.version};
      cash.at(u.account)=u.remaining;
    }
  }
  for (const auto& u:updates)
    std::cout<<"fund "<<u.account<<' '<<u.version<<' '<<u.base<<' '<<u.remaining<<' '<<family<<'\n';
  return true;
}

// Only the numeric stream entry point is public. No caller can pass an
// existing OMS to this owner or obtain its protected state.
class OfflineSeries final {
  OfflineSeries() = delete;
  static bool execute(PreallocatedRiskOmsV1&, const Instruction&, U, I&, I&, Result&, DayInventory&, QuantityUsage&);
public:
  static int run(bool series, bool stream=false,bool extended=false,bool limits=false);
};

// Single owner serializes all strategies and instruments against both caps.
// All allocations and wire operations happen outside this function.
inline bool OfflineSeries::execute(PreallocatedRiskOmsV1& core, const Instruction& x, U id,
                    I& account, I& family, Result& result, DayInventory& inventory, QuantityUsage& usage) {
  const I amount=x.margin+x.fee;
  const auto side=x.sell ? Side::Sell : Side::Buy;
  result.before=usage;
  result.status=usage.denied(x);
  if (result.status) return true;
  if (amount && amount>account) result.status=1;
  else if (amount && amount>family) result.status=2;
  else if (x.closing && !inventory.reserve(x,x.claim)) result.status=3;
  else {
    const ExecutionIntentV1 intent{id,1,x.account,x.trader,x.venue,x.instrument,
                                    side,x.ticks,x.lots,0};
    const RiskOmsCommandV1 cmd{id,id,intent,id,1,id};
    const auto admitted=core.apply(core.prepare_causal(cmd));
    if (admitted.status!=RiskOmsStatusV1::Applied || !admitted.hold ||
        admitted.hold->lots!=x.lots || !admitted.admission) return false;
    result.token=admitted.admission->token;
    usage.reserve(x);
    account-=amount;
    family-=amount;
    const auto replay=core.apply(core.prepare_causal(cmd));
    if (replay.status!=RiskOmsStatusV1::Replay || !replay.admission ||
        replay.admission->token!=result.token) return false;
  }
  return true;
}

inline int OfflineSeries::run(bool series, bool stream,bool extended,bool limits) {
  DayInventory inventory;
  constexpr U capacity=256;
  struct Lane {
    PreallocatedRiskOmsV1 core;
    U next{}, admitted{};
    QuantityUsage usage;
    // One initial and one terminal execution per order plus a shared
    // book budget of n intermediate partial reports. No hot-path resize.
    Lane(U n,bool live_book) : core(1,2*n,n,n,n,1,live_book ? 3*n : n,1) {}
  };
  std::map<std::pair<U,U>,Lane> lanes;
  std::map<U,I> cash;
  std::map<U,std::pair<I,U>> opening;
  std::map<U,U> venues;
  I family{},initial{};
  U master{},seen{},sequence{},partials{};
  std::vector<WorkingOrder> working(stream ? capacity : 0);
  do {
    U key{},count{};
    I total{};
    if (!(std::cin>>key>>total) || !key) return 2;
    if (stream && (total==-1 || total==-2)) {
      if (!seen || key!=master) return 3;
      if (total==-1 ? !update_working(working,sequence,partials,cash,family,inventory,extended) :
                       !allocate(cash,opening,family)) return 3;
      std::cout<<"end "<<master<<' '<<seen<<'\n';
      if (!std::cout.flush()) return 3;
      continue;
    }
    if (!(std::cin>>count) || total<0 || !count || count>64 ||
        count>capacity-seen) return 2;
    if (!seen) { master=key; initial=family=total; }
    if (key!=master || total!=initial) return 2;
    seen+=count;
    std::vector<Instruction> orders(count);
    std::vector<Result> results(count);
    std::vector<std::pair<Lane*,U>> bindings;
    bindings.reserve(count);
    std::map<U,std::pair<U,U>> routes;
    std::map<U,std::tuple<U,U,U,U,U,U>> grants;
    std::map<U,U> owners;
    U last_row=0,last_batch=0;
    for (auto& x:orders) {
      // Filtered rows can leave an entire batch absent from this stream.
      if (series && (!(std::cin>>x.batch) || !x.batch || x.batch>64 || x.batch<last_batch)) return 2;
      last_batch=x.batch;
      if (!(std::cin>>x.row>>x.account>>x.trader>>x.venue>>x.instrument>>x.route
            >>x.counter_version>>x.mandate>>x.revision>>x.fund_version>>x.sell>>x.lots>>x.filled
            >>x.cancel>>x.ticks>>x.available>>x.margin>>x.fee>>x.filled_margin>>x.filled_fee)
          || (extended && (!(std::cin>>x.closing>>x.hedge>>x.multiplier>>x.value) ||
                           x.closing>1 || x.hedge>1 || !x.multiplier || x.value<=0))
          || (limits && (!(std::cin>>x.max_order>>x.max_gross>>x.max_day) ||
                         x.max_order>999999999 || x.max_gross>999999999 || x.max_day>999999999))
          || x.row<=last_row || x.row>64 || !x.fund_version || !x.account || !x.trader || !x.venue || !x.instrument || !x.route ||
          !x.counter_version || !x.mandate || !x.revision || x.sell>1 || !x.lots ||
          x.lots>999999999 || (extended && x.value>INT64_MAX/static_cast<I>(x.lots)) ||
          x.filled>x.lots || x.cancel>1 || x.ticks<=0 ||
          (x.cancel && x.filled==x.lots) || (x.filled && !x.filled_margin && !x.closing) ||
          (x.filled==x.lots && (x.margin!=x.filled_margin || x.fee!=x.filled_fee)) ||
          x.available<0 || (x.closing ? x.margin!=0 : x.margin<=0) || x.fee<0 || x.margin>INT64_MAX-x.fee ||
          x.filled_margin<0 || x.filled_fee<0 || x.filled_margin>x.margin ||
          x.filled_fee>x.fee || (!x.filled && (x.filled_margin || x.filled_fee))) return 2;
      x.claim=seen-count+bindings.size()+1;
      const auto route=std::pair{x.route,x.counter_version};
      last_row=x.row;
      const auto grant=std::tuple{x.mandate,x.revision,x.fund_version,x.max_order,x.max_gross,x.max_day};
      if (venues.emplace(x.instrument,x.venue).first->second!=x.venue ||
          owners.emplace(x.mandate,x.account).first->second!=x.account ||
          routes.emplace(x.venue,route).first->second!=route ||
          grants.emplace(x.account,grant).first->second!=grant ||
          opening.emplace(x.account,std::pair{x.available,x.fund_version}).first->second!=
            std::pair{x.available,x.fund_version}) return 2;
      cash.try_emplace(x.account,x.available);
      const auto scope=std::pair{x.account,x.instrument};
      if (stream && lanes.size()>=32 && !lanes.count(scope)) return 2;
      const U n=stream ? capacity : count;
      auto [it,fresh]=lanes.try_emplace(scope,n,stream);
      auto& lane=it->second;
      if (fresh) {
        auto& core=lane.core;
        if (!core.preload_limit({1,x.account,x.instrument},n*999999999ULL)) return 2;
        // The sealed lane has one buy/sell pair per future command, as
        // in OfflineTraderImpl. Slots are never recycled or rebound.
        for (U i=1;i<=2*n;++i)
          if (!core.preload_order({1,i,1,x.account,x.venue,x.instrument,999999999,
                                   i%2 ? Side::Buy : Side::Sell})) return 2;
        if (!core.seal()) return 2;
        core.route_claim_state_.store(PreallocatedRiskOmsV1::kRouteFrozen);
        core.causal_transition_frozen_=true;
      }
      bindings.emplace_back(&lane,2*(lane.next++)+1+x.sell);
    }
    if (!stream && !(std::cin>>std::ws).eof()) return 2;
    for (U first=0,end=0;first<count;first=end) {
      while (end<count && orders[end].batch==orders[first].batch) ++end;
      gtrader::runtime::HotPathIoScopeV1 guard;
      for (U i=first;i<end;++i) {
        const auto& x=orders[i];
        const auto [lane,id]=bindings[i];
        if (!execute(lane->core,x,id,cash.at(x.account),family,results[i],inventory,lane->usage)) return 3;
      }
      // After each admission cut, release only confirmed residuals.
      for (U i=first;i<end;++i) {
        const auto& x=orders[i];
        auto& r=results[i];
        if (r.token) {
          const auto [lane,id]=bindings[i];
          if (r.token!=++lane->admitted || !apply_reports(lane->core,x,id,r.token,x.sell ? Side::Sell : Side::Buy)) return 3;
          if (extended && (!inventory.settle(x,x.claim,0,0,r.released,r.pnl) ||
                           !credit(cash.at(x.account),r.released) || !credit(family,r.released) ||
                           !credit(cash.at(x.account),r.pnl) || !credit(family,r.pnl))) return 3;
          if (extended && !lane->usage.report(x,0)) return 3;
          if (x.cancel) {
            const I release=(x.margin+x.fee)-(x.filled_margin+x.filled_fee);
            if (!credit(cash.at(x.account),release) || !credit(family,release)) return 3;
          }
        }
      }
      for (U i=first;i<end;++i) {
        const auto& x=orders[i];
        auto& r=results[i];
        r.account=cash.at(x.account);
        r.family=family;
        const auto [lane,id]=bindings[i];
        r.position=lane->core.position_lots(1,x.account,x.instrument).value_or(0);
        if (!r.token) continue;
        // Publish a book-wide serial only after reconciling the lane token.
        if (stream && !x.cancel && x.filled<x.lots)
          working[sequence]={x,&lane->core,id,r.token,false,&lane->usage};
        r.token=++sequence;
        const auto view=lane->core.order_view(1,id);
        if (!view) return 3;
        r.executed=view->executed;
        r.cancelled=view->cancelled;
        r.working=view->external;
      }
    }
    for (U i=0;i<count;++i) {
      const auto& x=orders[i];
      const auto& r=results[i];
      if (series) std::cout<<x.batch<<' ';
      std::cout<<x.row<<' '<<x.mandate<<' '<<x.revision<<' '<<x.counter_version<<' '
               <<x.fund_version<<' '<<r.status<<' '<<r.token<<' '<<r.account<<' '<<r.family
               <<' '<<r.executed<<' '<<r.cancelled<<' '<<r.working<<' '<<r.position;
      if (extended) std::cout<<' '<<r.released<<' '<<r.pnl;
      if (limits) std::cout<<' '<<x.max_order<<' '<<x.max_gross<<' '<<x.max_day
                           <<' '<<r.before.gross<<' '<<r.before.day;
      std::cout<<'\n';
    }
    if (stream) std::cout<<"end "<<master<<' '<<seen<<'\n';
    if (!std::cout.flush()) return 3;
    if (!stream) return 0;
  } while (!(std::cin>>std::ws).eof());
  return 0;
}
} // namespace family_admission

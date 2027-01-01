#include <gtrader/execution_projection/family_book_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include "family_inventory_v1.hpp"
#include <map>
#include <tuple>

namespace gtrader::execution_projection {
namespace {
using namespace trading_sim;
using namespace contracts;
using namespace family_detail;
using Book=ContinuousTradingV1::FamilyBook;
using Result=Book::Result;
struct Entry : Book::Instruction { U claim{}; };

// Per account and instrument, including all strategies, both sides and
// historical routes. Count working opens even before caps are configured.
struct QuantityUsage : Book::Usage {
  // Risk retains confirmed residuals for late trade/correction evidence.
  // They no longer consume customer cash or the two opening limits.
  U working{},confirmed{};
  bool matches(const PreallocatedRiskOmsV1& core,const Entry& x) const {
    return core.reserved_lots({1,x.account,x.instrument})==working+confirmed;
  }
  U denied(const Entry& x) const {
    if (x.max_order && x.lots>x.max_order) return 4;
    if (x.closing) return 0;
    if (x.max_gross && gross+x.lots>x.max_gross) return 5;
    if (x.max_day && day+x.lots>x.max_day) return 6;
    return 0;
  }
  void reserve(const Entry& x) {
    working+=x.lots;
    if (!x.closing) { gross+=x.lots; day+=x.lots; }
  }
  bool report(const Entry& x,U prior) {
    const U released=(x.cancel ? x.lots : x.filled)-prior;
    if (working<released) return false;
    working-=released;
    if (x.cancel) confirmed+=x.lots-x.filled;
    const U cancelled=(!x.closing && x.cancel) ? x.lots-x.filled : 0;
    const U reduced=x.closing ? x.filled-prior : cancelled;
    if (gross<reduced || day<cancelled) return false;
    gross-=reduced;
    day-=cancelled;
    return true;
  }
};

inline bool apply_reports(PreallocatedRiskOmsV1& core, const Entry& x,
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

// Each accepted working order retains its original routing and reservation.
// This is local to the simulation. No trading channel can publish these reports.
struct FamilyWorkingOrder {
  Entry order{};
  PreallocatedRiskOmsV1* core{};
  U id{},token{};
  bool pending{};
  QuantityUsage* usage{};
};

} // namespace

struct ContinuousTradingV1::FamilyBook::State {
  const std::thread::id owner=std::this_thread::get_id();
  const bool stream,extended;
  bool isolated{};
  DayInventory inventory;
  struct Closing {
    SettlementCut cut;
    Publication applied;
    std::vector<Mark> marks;
  };
  std::map<U,Closing> closings;
  struct Signal {
    Strategy binding;
    strategy_sim::InMemoryQuoteEvaluatorV1 evaluator;
    std::vector<U> rows;
    explicit Signal(const Strategy& b):binding(b),evaluator(b.config,b.reference) {}
  };
  std::map<U,Signal> signals;
  contracts::TradingDayV1 day{};
  U clock{};
  std::vector<Observation> observations;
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
  U master{},seen{},sequence{},partials{},version{};
  std::vector<FamilyWorkingOrder> working;
  State(bool live,bool intraday) : stream(live),extended(intraday),working(live ? capacity : 0) {}

  // Binding alone is configuration. The first complete observation or
  // admission pins an accountable balance even without an accepted order.
  bool initialized() const { return seen || !observations.empty(); }
  bool ready() const { return owner==std::this_thread::get_id() && !isolated; }

  static bool execute(PreallocatedRiskOmsV1& core,const Entry& x,U id,
                      I& account,I& family,Result& result,DayInventory& inventory,QuantityUsage& usage) {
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
      if (Group::reserve_order(core,cmd,result.token)!=RiskOmsStatusV1::Applied) return false;
      const auto hold=core.hold_view(1,id);
      if (!hold || hold->lots!=x.lots) return false;
      usage.reserve(x);
      account-=amount;
      family-=amount;
      const auto replay=core.apply(core.prepare_causal(cmd));
      if (replay.status!=RiskOmsStatusV1::Replay || !replay.admission ||
          replay.admission->token!=result.token) return false;
    }
    return true;
  }

  bool report(const Report& input,Confirmation& out) {
    const auto [serial,account,trader,instrument,phase,filled,margin,fee]=input;
    if (!serial || serial>sequence || phase<1 || phase>3) return false;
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
        if (!entry.usage || !entry.usage->report(x,entry.order.filled)) return false;
        entry.order=x;
        if (phase==2) entry.pending=false;
      }
      const auto view=core.order_view(1,entry.id);
      const auto hold=core.hold_view(1,entry.id);
      if (!view || !hold || hold->cancel_pending!=entry.pending ||
          hold->cancel_confirmed!=(phase==2) || view->executed!=filled ||
          view->external!=(phase==2 ? 0 : x.lots-filled) ||
          hold->lots!=view->external || hold->cancelled_lots!=view->cancelled ||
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
      const auto position=core.position_lots(1,account,instrument);
      if (!position || !entry.usage || !entry.usage->matches(core,x)) return false;
      result.position=*position;
      result.account=cash.at(account);
      result.family=family;
    }
    out={x.route,x.counter_version,result};
    return true;
  }

  bool allocate(std::span<Update> updates) {
    U before_sum{},after_sum{},last{};
    if (updates.empty() || updates.size()>capacity) return false;
    for (auto& u:updates) {
      const auto prior=u.prior;
      const auto before=u.before;
      if (u.account<=last || !prior || u.version<=prior || before<0 || u.base<0 ||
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
    return true;
  }

  bool prepare(const Instruction& x,U count) {
    if (venues.try_emplace(x.instrument,x.venue).first->second!=x.venue ||
        (opening.size()>=512 && !opening.contains(x.account)) ||
        opening.try_emplace(x.account,std::pair{x.available,x.fund_version}).first->second!=
            std::pair{x.available,x.fund_version}) return false;
    cash.try_emplace(x.account,x.available);
    const auto scope=std::pair{x.account,x.instrument};
    if (stream && lanes.size()>=32 && !lanes.count(scope)) return false;
    const U n=stream ? capacity : count;
    auto [it,fresh]=lanes.try_emplace(scope,n,stream);
    auto& lane=it->second;
    if (fresh) {
      auto& core=lane.core;
      if (!core.preload_limit({1,x.account,x.instrument},n*999999999ULL)) return false;
      // The sealed lane has one buy/sell pair per future command, as
      // in OfflineTraderImpl. Slots are never recycled or rebound.
      for (U i=1;i<=2*n;++i)
        if (!core.preload_order({1,i,1,x.account,x.venue,x.instrument,999999999,
                                 i%2 ? Side::Buy : Side::Sell})) return false;
      if (!Group::seal_book(core)) return false;
    }
    return true;
  }

  bool admit(U key,I total,std::span<const Instruction> input,std::span<Result> results) {
    const auto count=input.size();
    if (!key || (!stream && seen) || total<0 || !count || count>64 ||
        count>capacity-seen || results.size()!=count) return false;
    std::array<Entry,64> storage;
    auto orders=std::span{storage}.first(count);
    for (U i=0;i<count;++i) static_cast<Instruction&>(orders[i])=input[i];
    std::ranges::fill(results,Result{});
    if (!master) { master=key; initial=family=total; }
    if (key!=master || total!=initial) return false;
    seen+=count;
    std::array<std::pair<Lane*,U>,64> bindings;
    U bound{};
    std::map<U,std::pair<U,U>> routes;
    std::map<U,std::tuple<U,U,U,U,U,U>> grants;
    std::map<U,U> owners;
    U last_row=0,last_batch=0;
    for (auto& x:orders) {
      if (!x.batch || x.batch>64 || x.batch<last_batch) return false;
      last_batch=x.batch;
      if (x.overnight>1 || (x.overnight && (!extended || x.closing)) ||
          (extended && (x.closing>1 || x.hedge>2 || !x.multiplier || x.value<=0)) ||
          (!extended && (x.closing || x.hedge || x.multiplier || x.value || x.max_order || x.max_gross || x.max_day)) ||
          x.max_order>999999999 || x.max_gross>999999999 || x.max_day>999999999
          || x.row<=last_row || x.row>64 || !x.fund_version || !x.account || !x.trader || !x.venue || !x.instrument || !x.route ||
          !x.counter_version || !x.mandate || !x.revision || x.sell>1 || !x.lots ||
          x.lots>999999999 || (extended && x.value>INT64_MAX/static_cast<I>(x.lots)) ||
          x.filled>x.lots || x.cancel>1 || x.ticks<=0 ||
          (x.cancel && x.filled==x.lots) || (x.filled && !x.filled_margin && !x.closing) ||
          (x.filled==x.lots && (x.margin!=x.filled_margin || x.fee!=x.filled_fee)) ||
          x.available<0 || (x.closing ? x.margin!=0 : x.margin<=0) || x.fee<0 || x.margin>INT64_MAX-x.fee ||
          x.filled_margin<0 || x.filled_fee<0 || x.filled_margin>x.margin ||
          x.filled_fee>x.fee || (!x.filled && (x.filled_margin || x.filled_fee))) return false;
      x.claim=seen-count+bound+1;
      const auto route=std::pair{x.route,x.counter_version};
      last_row=x.row;
      const auto grant=std::tuple{x.mandate,x.revision,x.fund_version,x.max_order,x.max_gross,x.max_day};
      if (count>1 && (owners.emplace(x.mandate,x.account).first->second!=x.account ||
          routes.emplace(x.venue,route).first->second!=route ||
          grants.emplace(x.account,grant).first->second!=grant)) return false;
      if (!prepare(x,count)) return false;
      auto& lane=lanes.at({x.account,x.instrument});
      bindings[bound++]={&lane,2*(lane.next++)+1+x.sell};
    }
    for (U first=0,end=0;first<count;first=end) {
      while (end<count && orders[end].batch==orders[first].batch) ++end;
      gtrader::runtime::HotPathIoScopeV1 guard;
      for (U i=first;i<end;++i) {
        const auto& x=orders[i];
        const auto [lane,id]=bindings[i];
        if (!execute(lane->core,x,id,cash.at(x.account),family,results[i],inventory,lane->usage)) return false;
      }
      // After each admission cut, release only confirmed residuals.
      for (U i=first;i<end;++i) {
        const auto& x=orders[i];
        auto& r=results[i];
        if (r.token) {
          const auto [lane,id]=bindings[i];
          if (r.token!=++lane->admitted || !apply_reports(lane->core,x,id,r.token,x.sell ? Side::Sell : Side::Buy)) return false;
          if (extended && (!inventory.settle(x,x.claim,0,0,r.released,r.pnl) ||
                           !credit(cash.at(x.account),r.released) || !credit(family,r.released) ||
                           !credit(cash.at(x.account),r.pnl) || !credit(family,r.pnl))) return false;
          if (!lane->usage.report(x,0)) return false;
          if (x.cancel) {
            const I release=(x.margin+x.fee)-(x.filled_margin+x.filled_fee);
            if (!credit(cash.at(x.account),release) || !credit(family,release)) return false;
          }
        }
      }
      for (U i=first;i<end;++i) {
        const auto& x=orders[i];
        auto& r=results[i];
        r.account=cash.at(x.account);
        r.family=family;
        const auto [lane,id]=bindings[i];
        const auto position=lane->core.position_lots(1,x.account,x.instrument);
        if (!position || !lane->usage.matches(lane->core,x)) return false;
        r.position=*position;
        if (!r.token) continue;
        // Publish a book-wide serial only after reconciling the lane token.
        if (stream && !x.cancel && x.filled<x.lots)
          working[sequence]={x,&lane->core,id,r.token,false,&lane->usage};
        r.token=++sequence;
        const auto view=lane->core.order_view(1,id);
        const auto hold=lane->core.hold_view(1,id);
        if (!view || !hold || hold->lots!=view->external || hold->cancelled_lots!=view->cancelled || hold->cancel_confirmed!=bool(x.cancel) ||
            view->executed!=x.filled || view->cancelled!=(x.cancel ? x.lots-x.filled : 0)) return false;
        r.executed=view->executed;
        r.cancelled=view->cancelled;
        r.working=view->external;
      }
    }
    return true;
  }
};

Book::FamilyBook(bool stream,bool extended):state_(std::make_unique<State>(stream,extended)) {}
Book::~FamilyBook()=default;

std::optional<Book::Snapshot> Book::snapshot() const {
  const auto& s=*state_;
  if (!s.ready() || !s.initialized()) return {};
  Snapshot cut{s.master,s.seen,s.version,s.sequence,s.family};
  for (const auto& [key,lane]:s.lanes) {
    const auto reserved=lane.core.reserved_lots({1,key.first,key.second});
    if (!reserved || *reserved!=lane.usage.working+lane.usage.confirmed) return {};
    cut.working+=*reserved-lane.usage.confirmed;
    cut.gross+=lane.usage.gross;
    cut.day+=lane.usage.day;
  }
  return cut;
}

std::optional<Book::Checkpoint> Book::checkpoint(U master) const {
  const auto cut=snapshot();
  const auto& s=*state_;
  if (!cut || !s.stream || master!=cut->master || s.cash.size()!=s.opening.size()) return {};
  Checkpoint out{*cut,{},{},{},{},s.observations,{},{}};
  for (const auto& [venue,closing]:s.closings)
    if (closing.applied.revision) out.publications.push_back(closing.applied);
  for (const auto& pair:s.signals) out.strategies.push_back(pair.second.binding);
  out.balances.reserve(s.opening.size());
  out.scopes.reserve(s.lanes.size());
  for (const auto& [id,base]:s.opening) {
    const auto it=s.cash.find(id);
    if (it==s.cash.end()) return {};
    out.balances.push_back({id,base.second,base.first,it->second});
  }
  for (const auto& [k,lane]:s.lanes) {
    const auto position=lane.core.position_lots(1,k.first,k.second);
    if (!position) return {};
    const auto& u=lane.usage;
    out.scopes.push_back({k.first,k.second,u.working,u.confirmed,u.gross,u.day,*position,s.inventory.carry_lots(k.first,k.second)});
  }
  U working{};
  // Internal claims count attempts, public serials count admissions.
  // A rejected order can make these identifiers diverge.
  std::map<U,std::pair<U,U>> claims;
  out.orders.reserve(s.sequence);
  for (U i=0;i<s.sequence;++i) {
    const auto& entry=s.working[i];
    if (!entry.core) continue;
    const auto& x=entry.order;
    const auto order=entry.core->order_view(1,entry.id);
    const auto hold=entry.core->hold_view(1,entry.id);
    if (!order || !hold || !hold->lots || hold->cancel_confirmed ||
        hold->cancel_pending!=entry.pending || order->executed!=x.filled ||
        order->external!=hold->lots || hold->lots!=x.lots-x.filled) return {};
    if (x.closing && !claims.emplace(x.claim,std::pair{i+1,hold->lots}).second) return {};
    working+=hold->lots;
    out.orders.push_back({i+1,x.account,x.trader,x.instrument,x.route,x.counter_version,
                          x.filled,hold->lots,entry.pending,x.margin-x.filled_margin,x.fee-x.filled_fee,x.overnight});
  }
  if (working!=cut->working) return {};
  if (!s.inventory.visit_open([&](const auto& p) {
    U serial{};
    if (p.claim) {
      const auto it=claims.find(p.claim);
      if (it==claims.end() || it->second.second<p.lots) return false;
      serial=it->second.first;
      it->second.second-=p.lots;
    }
    out.parcels.push_back({p.account,p.instrument,p.route,p.version,p.hedge,p.sell,
                           p.multiplier,p.lots,serial,p.value,p.margin,p.overnight});
    return true;
  })) return {};
  for (const auto& claim:claims) if (claim.second.second) return {};
  return out;
}

std::optional<Book::SettlementCut> Book::cutoff(const SettlementKey& key) {
  auto& s=*state_;
  if (!s.ready() || !s.stream || !s.extended || !key.venue || !key.day.valid() ||
      key.master!=s.master || !s.initialized() || runtime::HotPathIoScopeV1::active()) return {};
  const auto prior=s.closings.find(key.venue);
  if (prior!=s.closings.end()) {
    const auto& old=prior->second;
    if (old.cut.key==key) return old.cut;
    if (!old.applied.revision || old.cut.key.day.calendar_id!=key.day.calendar_id ||
        old.cut.key.day.yyyymmdd>=key.day.yyyymmdd) return {};
  }
  if (key.version!=s.version || !std::ranges::any_of(s.venues,[&](const auto& entry){
        return entry.second==key.venue;
      })) return {};
  const auto image=checkpoint(key.master);
  if (!image) return {};
  SettlementCut cut{key,{}};
  for (const auto& p:image->parcels)
    if (s.venues.at(p.instrument)==key.venue) cut.parcels.push_back(p);
  // Allocate before altering the live tags. No copy of the order book
  // is ever installed over fills or cancellation reports.
  State::Closing closing{cut,{},std::vector<Mark>(cut.parcels.size())};
  s.closings.insert_or_assign(key.venue,std::move(closing));
  U row{};
  s.inventory.update_open([&](auto& p){
    if (s.venues.at(p.instrument)==key.venue) p.cut_row=++row;
  });
  return cut;
}

std::optional<Book::Publication> Book::publish(const SettlementKey& key,U revision,
                                              std::span<const Mark> marks) {
  auto& s=*state_;
  if (!s.ready() || runtime::HotPathIoScopeV1::active()) return {};
  const auto it=s.closings.find(key.venue);
  if (it==s.closings.end()) return {};
  auto& session=it->second;
  if (session.cut.key!=key || !revision || marks.size()!=session.cut.parcels.size()) return {};
  if (revision==session.applied.revision) {
    if (!std::ranges::equal(marks,session.marks)) return {};
    return session.applied;
  }
  if (revision!=session.applied.revision+1 || s.version==UINT64_MAX) return {};
  // One valuation and multiplier per instrument across all accounts,
  // sides and historical routes. The book has at most 32 lanes.
  struct Price { U instrument,multiplier; I value; };
  std::array<Price,32> prices{};
  U instruments{};
  for (U i=0;i<marks.size();++i) {
    const auto& m=marks[i];
    const auto& p=session.cut.parcels[i];
    const auto n=static_cast<I>(p.lots);
    U index{};
    while (index<instruments && prices[index].instrument!=p.instrument) ++index;
    if (index==instruments) {
      if (instruments==prices.size()) return {};
      prices[instruments++]={p.instrument,p.multiplier,m.unit_value};
    }
    if (prices[index].value!=m.unit_value || prices[index].multiplier!=p.multiplier ||
        m.original!=p || m.unit_value<=0 || m.margin_per_lot<=0 ||
        m.unit_value>INT64_MAX/n || m.margin_per_lot>INT64_MAX/n ||
        m.pnl!=(p.sell ? p.value-m.unit_value : m.unit_value-p.value)*n) return {};
  }

  // A post-cut close already realised its full gain from the previous
  // basis. Rebase only surviving lots. A split or pending cancellation
  // keeps its claim, while a later open has no cut row to reprice.
  struct Cash { I* live; I remaining; };
  std::array<Cash,32> accounts{};
  U count{};
  I family=s.family;
  const bool valid=s.inventory.visit_open([&](const auto& p){
    if (!p.cut_row || s.venues.at(p.instrument)!=key.venue) return true;
    if (p.cut_row>marks.size()) return false;
    const auto& m=marks[p.cut_row-1];
    const auto n=static_cast<I>(p.lots);
    const I pnl=(p.sell ? p.value-m.unit_value : m.unit_value-p.value)*n;
    const I released=p.margin-m.margin_per_lot*n;
    auto* live=&s.cash.at(p.account);
    U index{};
    while (index<count && accounts[index].live!=live) ++index;
    if (index==count) {
      if (count==accounts.size()) return false;
      accounts[count++]={live,*live};
    }
    return credit(accounts[index].remaining,released) && credit(accounts[index].remaining,pnl) &&
           credit(family,released) && credit(family,pnl);
  });
  if (!valid) return {};
  s.inventory.update_open([&](auto& p){
    if (!p.cut_row || s.venues.at(p.instrument)!=key.venue) return;
    const auto& m=marks[p.cut_row-1];
    p.value=m.unit_value;
    p.margin=m.margin_per_lot*static_cast<I>(p.lots);
  });
  for (U i=0;i<count;++i) *accounts[i].live=accounts[i].remaining;
  s.family=family;
  std::ranges::copy(marks,session.marks.begin());
  session.applied={key,revision,++s.version};
  return session.applied;
}

bool Book::bind(U key,I total,contracts::TradingDayV1 day,std::span<const Strategy> bindings) {
  auto& s=*state_;
  if (!s.ready() || !s.stream || !s.extended || !key || total<0 ||
      (s.master && (s.master!=key || s.initial!=total)) ||
      (!s.signals.empty() && s.day!=day) ||
      !day.valid() || bindings.empty() || bindings.size()>32-s.signals.size()) return false;
  s.isolated=true;
  U budget{};
  for (const auto& pair:s.signals) budget+=pair.second.binding.config.max_sequence;
  for (const auto& b:bindings) {
    const auto& c=b.config;
    const auto& r=b.reference;
    if (!b.id || c.source.tenant!=1 || c.max_sequence>capacity ||
        r.calendar.id!=day.calendar_id || r.calendar.revision!=day.calendar_revision ||
        r.instrument.contract_multiplier.scale || c.lots>999999999) return false;
    for (const auto& pair:s.signals) {
      const auto& old=pair.second.binding;
      if (old.reference.currency!=r.currency || old.reference.calendar!=r.calendar ||
          (old.config.instrument==c.instrument && old.reference.instrument!=r.instrument)) return false;
    }
    Instruction seed{};
    seed.account=c.account;
    seed.instrument=c.instrument;
    seed.venue=c.venue;
    seed.available=b.available;
    seed.fund_version=b.fund_version;
    if (b.available<0 || !b.fund_version || !r.valid() || !s.prepare(seed,capacity)) return false;
    auto [it,fresh]=s.signals.try_emplace(b.id,b);
    if (!fresh || !it->second.evaluator.preallocate_history()) return false;
    it->second.rows.reserve(c.max_sequence);
    budget+=c.max_sequence;
  }
  s.observations.reserve(budget);
  if (!s.master) {
    s.master=key;
    s.initial=s.family=total;
  }
  s.day=day;
  s.isolated=false;
  return true;
}

BusinessStepV1 Book::quote(U key,U strategy,const strategy_sim::NormalizedTopOfBookV1& q,
                            U evaluated,U now,const Instruction& x,Result& result,bool conditional) {
  using Q=strategy_sim::QuoteDecisionStatusV1;
  auto& s=*state_;
  result={};
  if (!s.ready() || !key || key!=s.master || q.trading_day!=s.day || now<s.clock ||
      !s.signals.contains(strategy)) return Step::Refused;
  auto& signal=s.signals.at(strategy);
  if (x.hedge>2 || x.overnight>1) return Step::Refused;
  if (!signal.rows.empty()) {
    const auto& first=s.observations[signal.rows.front()].terms;
    if (first.hedge!=x.hedge || first.overnight!=x.overnight) return Step::Refused;
  }
  if (conditional!=signal.binding.conditional) return Step::Refused;
  // Preserve original-sequence replay checks. Once fired, no subsequent
  // sequence can re-arm the same condition, even after funds are released.
  if (conditional && !signal.rows.empty() && q.sequence>signal.rows.size()) {
    const auto& last=s.observations[signal.rows.back()];
    if (last.status || last.token) return Step::Refused;
  }
  const auto& c=signal.binding.config;
  const MemoryDispatchTimeV1 time{q.exchange_time_ns,q.receive_time_ns,evaluated,c.max_age_ns};
  if (!time.fresh(now,0) || !q.sequence || q.sequence>c.max_sequence ||
      q.source!=c.source || q.venue!=c.venue || q.instrument!=c.instrument ||
      x.account!=c.account || x.trader!=c.book || x.venue!=c.venue || x.instrument!=c.instrument ||
      x.sell!=U(c.side==Side::Sell) || x.ticks!=c.threshold_ticks || x.lots!=c.lots ||
      x.multiplier!=U(signal.binding.reference.instrument.contract_multiplier.coefficient) ||
      x.closing || x.filled || x.cancel || x.filled_fee || x.filled_margin) return Step::Refused;
  s.isolated=true;
  strategy_sim::QuoteDecisionV1 decision;
  {
    runtime::HotPathIoScopeV1 guard;
    // All strategies reading a feed must agree on the original observation.
    for (const auto& pair:s.signals) {
      const auto& peer=pair.second;
      const auto& other=peer.binding.config;
      if (other.source==q.source && other.instrument==q.instrument && q.sequence<=peer.rows.size() &&
          s.observations[peer.rows[q.sequence-1]].quote!=q) return Step::Isolated;
    }
    decision=signal.evaluator.evaluate(q,evaluated);
  }
  if (decision.status==Q::ReplayCandidate || decision.status==Q::ReplayNoSignal) {
    s.isolated=false;
    return Step::Replay;
  }
  if (decision.status==Q::Candidate) {
    // The evaluator supplies the intent. Map its sequence to the same OMS
    // slot namespace as a direct order; keep the source identity in the cut.
    if (!decision.intent) return Step::Isolated;
    auto order=x;
    order.ticks=decision.intent->limit_price_ticks;
    order.lots=decision.intent->open_quantity_lots;
    Result row{};
    if (!s.admit(key,s.initial,{&order,1},{&row,1})) return Step::Isolated;
    result=row;
  } else if (decision.status!=Q::NoSignal) return Step::Isolated;
  s.clock=now;
  signal.rows.push_back(s.observations.size());
  s.observations.push_back({strategy,evaluated,now,++s.version,result.status,result.token,q,x});
  s.isolated=false;
  return result.token ? Step::Reserved : Step::Observed;
}

bool Book::admit(U key,I total,std::span<const Instruction> orders,std::span<Result> out) {
  auto& s=*state_;
  if (!s.ready()) return false;
  s.isolated=true;
  std::array<Result,64> staged{};
  if (out.size()>staged.size() ||
      !s.admit(key,total,orders,std::span{staged}.first(out.size()))) return false;
  std::copy_n(staged.begin(),out.size(),out.begin());
  ++s.version;
  s.isolated=false;
  return true;
}

bool Book::report(U key,const Report& input,Confirmation& out) {
  auto& s=*state_;
  if (!s.ready()) return false;
  s.isolated=true;
  if (!s.stream || !s.seen || key!=s.master || !s.report(input,out)) return false;
  ++s.version;
  s.isolated=false;
  return true;
}

bool Book::allocate(U key,std::span<Update> changes) {
  auto& s=*state_;
  if (!s.ready()) return false;
  s.isolated=true;
  if (!s.stream || !s.initialized() || key!=s.master || changes.size()>capacity) return false;
  std::array<Update,capacity> staged{};
  std::ranges::copy(changes,staged.begin());
  if (!s.allocate(std::span{staged}.first(changes.size()))) return false;
  std::copy_n(staged.begin(),changes.size(),changes.begin());
  ++s.version;
  s.isolated=false;
  return true;
}
} // namespace gtrader::execution_projection

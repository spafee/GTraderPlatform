#include "counter_cash_v1.hpp"
#include "memory_gateway_v1.hpp"
#include <gtrader/execution_projection/counter_recovery_v1.hpp>
#include <gtrader/execution_projection/leased_counter_v1.hpp>
#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <map>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>

namespace gtrader::execution_projection {

std::string counter_parent_binding_v1(const CounterAccountV1& account,
    const CounterStrategyDirectoryV1& directory,const CounterParentAllocationV1& parents) {
  if (runtime::HotPathIoScopeV1::active() ||
      account.trading_day!=directory.range().scope.trading_day) return {};
  // The byte strings are untrusted lengths. Preserve every leading zero
  // and whitespace character and never join variable keys with delimiters.
  std::string receipt="CPB1";
  const auto field=[&](const std::string& bytes) {
    const std::uint64_t n=bytes.size();
    for (int shift=56;shift>=0;shift-=8)
      receipt.push_back(static_cast<char>((n>>shift)&255));
    receipt.append(bytes);
  };
  for (const auto* name:{&account.broker,&account.investor,&account.unit,&account.exchange,
                         &account.instrument,&account.cash_account,&account.currency,
                         &account.business}) field(*name);
  field(directory.binding());
  field(parents.binding());
  return receipt;
}

namespace {
using Word=std::uint64_t;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using State=CounterOrderStatusV1;
using Result=MemoryRecoveryV1;

bool identifier(const std::string& id,std::size_t limit=SIZE_MAX) {
  return id.size()<=limit && id.find_first_not_of(' ')!=std::string::npos &&
         id.find('\0')==std::string::npos;
}

// Only an explicitly certified, closed enumeration replaces the issuer's
// submit list. Neither mode infers attempted cancels from order status.
using Source=CounterIssuedReferencesV1::Source;
using Cancels=std::map<Word,Word>;
struct IssuedReference {
  Word ref;
  const Source* source;
  CounterRequestV1 decode(const CounterReferenceRangeV1& r,const Cancels& cancels,
      std::span<const InMemoryExecutionSlotV1> layout,std::size_t rank) const {
    const auto offset=(ref-r.first_ref)/r.strategy_count;
    const auto& slot=layout[r.dense ? rank : offset%r.slots];
    const auto cancel=cancels.find(ref);
    return {{source->front,source->session,std::to_string(ref)},slot.event_id,slot.order_id,
            slot.order_revision,slot.reservation_id,slot.plan_id,offset/r.stride()+1,
            cancel==cancels.end() ? 0 : cancel->second};
  }
};

bool index_references(const CounterAuthorityV1& a,const CounterSnapshotV1& q,
    const CounterReferenceRangeV1& r,const Cancels& cancels,
    std::span<const InMemoryExecutionSlotV1> layout,Source& original,
    std::vector<IssuedReference>& out) {
  if (!a.requests.empty() || (a.numbered && a.enumerated) ||
      !r.matches(a.scope,a.config_version,a.strategy.max_sequence,layout) ||
      a.request_count<a.order_count || a.request_count-a.order_count!=cancels.size()) return false;
  if (a.strategy_directory) {
    if (a.strategy_directory->range()!=r ||
        a.issued_strategy_binding.empty() ||
        a.strategy_directory->binding()!=a.issued_strategy_binding ||
        (a.enumerated && !a.strategy_directory->session(a.enumerated->front,a.enumerated->session)))
      return false;
  } else if (r.dense || r.pooled || r.strategy_count!=1 || !a.issued_strategy_binding.empty()) return false;
  std::size_t matched=0;
  out.reserve(a.order_count);
  const auto add=[&](Word ref,const Source& s) {
    if (ref<r.first_ref || (a.strategy_directory &&
        !a.strategy_directory->session(s.front,s.session))) return false;
    const auto ordinal=(ref-r.first_ref)/r.strategy_count;
    const auto quote=ordinal/r.stride()+1;
    if (quote>a.last_quote || ordinal%r.stride()>=quote) return false;
    if (const auto it=cancels.find(ref);it!=cancels.end()) {
      if (!it->second) return false;
      ++matched;
    }
    out.push_back({ref,&s});
    return true;
  };
  if (a.enumerated) {
    const auto& e=*a.enumerated;
    if (!e.all_submissions || !e.all_trades || !e.prior_requests_final ||
        e.cut!=a.cut || !e.front || !e.session || e.order_request!=a.query_requests[0] ||
        e.trade_request!=a.query_requests[1]) return false;
    original.front=e.front;
    original.session=e.session;
    for (const auto& row:q.orders) {
      const auto& id=row.client;
      if (id.front!=e.front || id.session!=e.session || id.order_ref.size()!=12) return false;
      Word ref=0;
      for (char c:id.order_ref) {
        if (c<'0' || c>'9') return false;
        ref=10*ref+(c-'0');
      }
      if (!add(ref,original)) return false;
    }
  } else {
    std::set<std::pair<Word,Word>> sessions;
    if (a.numbered->sources.size()>a.order_count) return false;
    for (const auto& s:a.numbered->sources) {
      if (!s.front || !s.session || s.references.empty() ||
          !sessions.emplace(s.front,s.session).second ||
          s.references.size()>a.order_count-out.size()) return false;
      for (const auto ref:s.references) if (!add(ref,s)) return false;
    }
  }
  if (out.size()!=a.order_count || matched!=cancels.size()) return false;
  // Numbering is monotone in quote order. Equal quotes fail in the join.
  if (!std::ranges::is_sorted(out,{},&IssuedReference::ref))
    std::ranges::sort(out,{},&IssuedReference::ref);
  return true;
}

bool covered(const CounterAuthorityV1& a,const CounterSnapshotV1& q) {
  if (a.trade_id_rule!=CounterTradeIdRuleV1::Explicit &&
      a.trade_id_rule!=CounterTradeIdRuleV1::Decimal9To16) return false;
  const auto& k=a.account;
  for (const auto* name:{&k.broker,&k.investor,&k.unit,&k.exchange,&k.instrument,
                         &k.cash_account,&k.currency,&k.business})
    if (!identifier(*name)) return false;
  if (a.strategy_directory && a.strategy_directory->range().pooled!=bool(a.parent_allocation))
    return false;
  if (a.parent_allocation) {
    if (!a.strategy_directory || a.parent_orders!=a.parent_allocation->parent_count() ||
        a.issued_parent_binding.empty() ||
        !a.parent_allocation->fits(*a.strategy_directory,a.strategy.lots) ||
        a.issued_parent_binding!=counter_parent_binding_v1(k,*a.strategy_directory,*a.parent_allocation))
      return false;
    if (a.parent_fills && (a.parent_fills->fills.empty() || a.parent_fills->cut!=a.cut ||
        a.parent_fills->parent_binding!=a.issued_parent_binding)) return false;
    if (const auto& grant=a.parent_continuation; grant &&
        (grant->parent_binding!=a.issued_parent_binding || grant->strategy!=a.strategy ||
         grant->cut!=a.cut || grant->exclusive_epoch!=a.exclusive_epoch ||
         grant->last_quote!=a.last_quote || grant->quote_barrier!=a.quote_barrier)) return false;
  } else if (a.parent_orders!=0 || !a.issued_parent_binding.empty() || a.parent_fills ||
             a.parent_continuation)
    return false;
  if (const auto& batch=a.final_cancel_rejections; batch &&
      (!batch->complete || batch->account!=k || batch->cut!=a.cut || batch->by_request.empty()))
    return false;
  const auto& opening=a.opening;
  const auto& cut=a.required_settlement;
  const auto& calendar=a.reference.calendar;
  if (cut.closed_day>=k.trading_day || cut.closed_day>UINT32_MAX ||
      !contracts::TradingDayV1{calendar.id,calendar.revision,
                              static_cast<std::uint32_t>(cut.closed_day)}.valid() ||
      !cut.batch || !cut.adjusted_through ||
      !opening.final || !opening.flat || opening.account!=k || opening.coverage!=cut ||
      !opening.balance || !a.fee_per_lot ||
      a.unsettled_adjustments!=0 || a.missing_originals!=0 ||
      q.login!=a.login || a.login.broker!=k.broker || a.login.trading_day!=k.trading_day ||
      !a.login.front || !a.login.session || !identifier(a.login.maximum_ref,12)) return false;
  if (!a.old_sender_isolated || !a.exclusive || !a.final_cut ||
      !a.retired_epoch || a.retired_epoch>=a.exclusive_epoch ||
      !a.cut || !a.config_version || !a.strategy.lots ||
      !a.quote_barrier || a.last_quote>a.strategy.max_sequence ||
      k.trading_day!=a.scope.trading_day || !q.position || !q.funds ||
      q.orders.size()!=a.order_count) return false;
  std::set<Word> seen;
  for (std::size_t i=0;i<q.ends.size();++i) {
    const auto& end=q.ends[i];
    if (!end.complete || end.error || end.cut!=a.cut || !end.request_id ||
        end.request_id!=a.query_requests[i] || !seen.insert(end.request_id).second) return false;
  }
  if (!a.detail_request) return !q.detail_end && q.open_lots.empty();
  return !seen.contains(a.detail_request) && q.detail_end && q.detail_end->complete &&
         !q.detail_end->error && q.detail_end->request_id==a.detail_request &&
         q.detail_end->cut==a.cut;
}

// Fixed minor units, a single open-only direction and no other cash flows.
// The broker's available amount already includes the existing freezes.
std::optional<Word> budget(const CounterAuthorityV1& a,const CounterSnapshotV1& q,
                           Word fills,Word working) {
  const auto& p=*q.position;
  const auto& f=*q.funds;
  const bool buy=a.strategy.side==contracts::Side::Buy;
  if (p.long_prior || p.short_prior || p.long_frozen || p.short_frozen ||
      p.long_today!=(buy?fills:0) || p.short_today!=(buy?0:fills) ||
      *a.fee_per_lot>UINT64_MAX-a.margin_per_lot) return {};
  const auto cash=detail::counter_cash({*a.opening.balance,a.margin_per_lot,*a.fee_per_lot},
                                       fills,working,detail::PendingFees::ReserveWorking);
  if (!cash || p.used_margin!=cash->used || p.frozen_margin!=cash->frozen ||
      f.current_margin!=cash->used || f.frozen_margin!=cash->frozen ||
      f.commission!=cash->commission || f.frozen_commission!=cash->frozen_commission ||
      f.frozen_cash || f.balance!=cash->balance || f.available!=cash->available) return {};
  return f.available/(a.margin_per_lot+*a.fee_per_lot)/a.strategy.lots;
}

// The issuer fixes the rule, never the order of the returned query rows.
// All three key spaces still receive exact collision checks at this cut.
Word execution_id(const CounterAuthorityV1& a,const std::string& key) {
  if (!identifier(key,20)) return 0;
  if (key.size()>8) {
    if (a.trade_id_rule==CounterTradeIdRuleV1::Decimal9To16) {
      if (const auto id=counter_decimal_trade_id_v1(key)) return id;
    }
    const auto it=a.extended_trade_ids.find(key);
    // A raw short key contains no NUL. Reserve a trailing zero byte for
    // authority-assigned IDs so a later cut cannot alias a prior short key.
    return it!=a.extended_trade_ids.end() && !(it->second&0xff) ? it->second : 0;
  }
  Word id=0;
  for (unsigned char byte:key) id=(id<<8)|byte;
  return id;
}

struct Route {
  Fact submit;
  Word cancel{},reference{};
  const CounterOrderRowV1* row;
  std::map<Word,const CounterTradeV1*> trades;
};

struct Projection {
  const CounterAuthorityV1& a;
  std::vector<Route> routes;
  std::map<Word,const CounterTradeV1*> trades;
  Word filled{},working{};

  Result join(const CounterSnapshotV1& q,std::span<const InMemoryExecutionSlotV1> layout) {
    std::vector<IssuedReference> refs;
    std::vector<const CounterRequestV1*> sorted;
    Source original{};
    const auto* range=a.numbered ? &a.numbered->range : a.enumerated ? &a.enumerated->range : nullptr;
    const auto* cancels=a.numbered ? &a.numbered->cancels : a.enumerated ? &a.enumerated->cancels : nullptr;
    if (range) {
      if (!index_references(a,q,*range,*cancels,layout,original,refs)) return Result::Incomplete;
    } else {
      if (a.strategy_directory || !a.issued_strategy_binding.empty() ||
          a.requests.size()!=a.order_count) return Result::Incomplete;
      constexpr auto key=&CounterRequestV1::quote_sequence;
      if (!std::ranges::is_sorted(a.requests,{},key)) {
        sorted.reserve(a.order_count);
        for (const auto& r:a.requests) sorted.push_back(&r);
        std::ranges::sort(sorted,{},key);
      }
    }
    // Keep only borrowed keys in the temporary lookup tables. The grant
    // takes its own copy of surviving identities after reconciliation.
    const auto client_less=[](const auto* l,const auto* r) { return *l<*r; };
    std::map<const CounterClientKeyV1*,const CounterOrderRowV1*,decltype(client_less)> by_client;
    std::map<std::string_view,std::size_t> by_venue;
    for (const auto& row:q.orders)
      if (!by_client.emplace(&row.client,&row).second) return Result::StateMismatch;
    routes.reserve(a.order_count);
    const auto& s=a.scope;
    Word previous=0,commands=0;
    std::size_t denials=0;
    CounterRequestV1 decoded;
    for (std::size_t i=0;i<a.order_count;++i) {
      if (range) decoded=refs[i].decode(*range,*cancels,layout,i);
      const auto& r=range ? decoded : (sorted.empty() ? a.requests[i] : *sorted[i]);
      const auto found=by_client.find(&r.client);
      if (found==by_client.end()) return Result::Incomplete;
      const auto& o=*found->second;
      by_client.erase(found);
      if (!o.confirmed) return Result::Incomplete;
      if (r.cancel_request_id && o.status==State::Filled) {
        // A full fill cannot distinguish a rejected cancel from a successful
        // cancel followed by late executions. Require independent finality.
        if (!a.final_cancel_rejections) return Result::Incomplete;
        const auto& rejected=a.final_cancel_rejections->by_request;
        const auto it=rejected.find(r.cancel_request_id);
        if (it==rejected.end()) return Result::Incomplete;
        if (it->second.client!=r.client || it->second.order_sys_id!=o.order_sys_id ||
            o.filled!=o.lots || o.working) return Result::StateMismatch;
        ++denials;
      } else if (bool(r.cancel_request_id)!=(o.status==State::Cancelled)) {
        return Result::Incomplete;
      }
      if (!r.client.front || !r.client.session || !identifier(r.client.order_ref,12) ||
          !o.day_limit_open_speculative || o.side!=a.strategy.side ||
          o.limit_ticks!=a.strategy.threshold_ticks || o.lots!=a.strategy.lots ||
          r.quote_sequence<=previous || r.quote_sequence>a.last_quote ||
          r.quote_sequence>UINT64_MAX-a.strategy.intent_id_base ||
          o.filled>o.lots || o.working>o.lots-o.filled) return Result::StateMismatch;
      if (!o.order_sys_id.empty() || o.status!=State::Rejected) {
        if (!identifier(o.order_sys_id,20) ||
            !by_venue.emplace(o.order_sys_id,routes.size()).second)
          return Result::StateMismatch;
      }
      previous=r.quote_sequence;
      commands+=1+bool(r.cancel_request_id);
      // The single simulation Risk kernel starts at one and consumes a
      // token only on successful submit. replay_submit verifies each token.
      const ems::RoutePlanV1 plan{r.plan_id,a.strategy.intent_id_base+r.quote_sequence,
          s.tenant_id,s.account_id,r.order_id,r.revision,r.reservation_id,s.venue_id,
          s.instrument_id,o.lots,routes.size()+1,o.side,o.limit_ticks,s.venue_session_id};
      const Fact submit{0,Kind::Submit,plan,r.quote_sequence,0,r.event_id,0,0,o.lots};
      routes.push_back({submit,r.cancel_request_id,range ? refs[i].ref : 0,&o,{}});
      if (o.filled>INT64_MAX-filled || o.working>UINT64_MAX-working) return Result::StateMismatch;
      filled+=o.filled;
      working+=o.working;
    }
    if (commands!=a.request_count || !by_client.empty()) return Result::Incomplete;
    if (a.final_cancel_rejections && denials!=a.final_cancel_rejections->by_request.size())
      return Result::StateMismatch;
    std::size_t extended=0;
    for (const auto& t:q.trades) {
      const auto id=execution_id(a,t.trade_id);
      const auto venue=by_venue.find(t.order_sys_id);
      if (!id || venue==by_venue.end() || !t.regular_open_speculative ||
          t.order_ref!=routes[venue->second].row->client.order_ref ||
          t.side!=a.strategy.side) return Result::StateMismatch;
      auto [it,inserted]=trades.emplace(id,&t);
      if (!inserted && *it->second!=t) return Result::StateMismatch;
      // Exactly the external mappings have a zero final byte. Require all
      // of them to be used, rejecting overrides even for decimal keys.
      if (inserted && !(id&0xff)) ++extended;
      routes[venue->second].trades.emplace(id,&t);
    }
    if (extended!=a.extended_trade_ids.size()) return Result::StateMismatch;
    if (a.detail_request) {
      if (q.open_lots.size()!=trades.size()) return Result::Incomplete;
      std::set<Word> lots;
      for (const auto& detail:q.open_lots) {
        const auto id=execution_id(a,detail.trade_id);
        const auto it=trades.find(id);
        if (it==trades.end() || !lots.insert(id).second ||
            it->second->trade_id!=detail.trade_id || it->second->lots!=detail.lots ||
            it->second->price_ticks!=detail.price_ticks) return Result::StateMismatch;
      }
    }
    return trades.size()==a.trade_count ? Result::Ready : Result::Incomplete;
  }

  // Preserve every verified local byte's logical value and ordering. No
  // inference from quantity and price may substitute for a trade identity.
  bool prefix(SimulatedCounterV1& counter,std::span<const Fact> local) {
    std::map<Word,std::size_t> by_plan;
    for (std::size_t i=0;i<routes.size();++i)
      if (!by_plan.emplace(routes[i].submit.plan.plan_id,i).second) return false;
    for (auto f:local) {
      if (f.delivery_sequence!=counter.facts().size()+1) return false;
      const auto delivery=f.delivery_sequence;
      f.delivery_sequence=0;
      const auto plan=by_plan.find(f.plan.plan_id);
      if (plan==by_plan.end()) return false;
      auto& route=routes[plan->second];
      if (f.kind==Kind::Submit) {
        if (counter.orders().size()!=plan->second || route.submit!=f) return false;
      } else if (f.kind==Kind::Fill) {
        const auto match=route.trades.find(f.execution_id);
        if (match==route.trades.end() || match->second->lots!=f.lots ||
            match->second->price_ticks!=f.price_ticks) return false;
        route.trades.erase(match);
      } else if (f.kind==Kind::Cancelled || f.kind==Kind::CancelRequest) {
        if (route.cancel!=f.cancel_request_id ||
            (f.kind==Kind::Cancelled && route.row->status!=State::Cancelled)) return false;
      } else if ((f.kind==Kind::Rejected)!=(route.row->status==State::Rejected)) {
        return false;
      }
      if (!counter.record(a.scope,f) || counter.facts().size()!=delivery) return false;
    }
    return true;
  }

  // Emit deterministic local projection events for the missing suffix.
  // These IDs and sequence positions do not attest historical packet order.
  bool complete(SimulatedCounterV1& counter,Word initial) const {
    std::vector<CounterOrderQueryV1> rows;
    rows.reserve(routes.size());
    Word sequence=1,event=UINT64_MAX;
    std::set<Word> used{initial};
    for (const auto& f:counter.facts()) if (f.source_sequence) {
      sequence=f.source_sequence;
      used.insert(f.event_id);
    }
    for (std::size_t i=0;i<routes.size();++i) {
      const auto& r=routes[i];
      const auto& order=r.submit;
      const auto& o=*r.row;
      rows.push_back({order.plan.order_id,o.side,o.limit_ticks,o.lots,o.filled,o.working,o.status});
      if (i>=counter.orders().size() && !counter.record(a.scope,order)) return false;
      const auto& current=counter.orders()[i];
      const auto emit=[&](Kind kind,Word lots=0,Word execution=0,std::int64_t price=0) {
        while (used.contains(event)) --event;
        return counter.record(a.scope,{0,kind,order.plan,order.quote_sequence,++sequence,
              event--,execution,kind==Kind::Cancelled ? r.cancel : 0,lots,price});
      };
      const auto restore_cancel=[&] {
        return current.cancel_request_id==r.cancel ||
            counter.record(a.scope,{0,Kind::CancelRequest,order.plan,
                 order.quote_sequence,0,r.cancel,0,r.cancel});
      };
      // Restore the attempted cancel before missing fills consume the last
      // lot. Never move a recorded fill or synthesize a Cancelled report.
      if (r.cancel && o.status==State::Filled && !restore_cancel()) return false;
      if (o.status==State::Working && !current.accepted && !emit(Kind::Accepted))
        return false;
      for (const auto& [id,t]:r.trades)
        if (!emit(Kind::Fill,t->lots,id,t->price_ticks)) return false;
      if (o.status==State::Rejected && !current.rejected && !emit(Kind::Rejected))
        return false;
      if (o.status==State::Cancelled && !current.cancelled &&
          (!restore_cancel() || !emit(Kind::Cancelled,order.lots-current.filled))) return false;
    }
    const auto& s=a.scope;
    const CounterQueryScopeV1 account{s.tenant_id,s.account_id,s.venue_id,s.instrument_id,
        s.trading_day,s.venue_session_id,s.producer_id,s.partition_key,s.epoch};
    const auto position=static_cast<std::int64_t>(filled);
    return counter.fence_and_close({rows.size(),counter.facts().size(),sequence,
        a.strategy.side==contracts::Side::Buy ? position : -position,account},rows);
  }
};
} // namespace

// The preceding grant is a lower bound, never a source of send permission.
// Retain one generation of existing slots, not another journal. Only external
// identifiers and sealed quantities absent from those slots need a cold copy.
struct CounterSendFenceV1::Grant {
  using Session=InMemoryExecutionV1::Session;
  struct Identity {
    CounterClientKeyV1 client;
    std::string venue;
    State status;
    Word filled;
  };
  // A verified cut survives a failed final endpoint bind. In that case
  // keep the sealed projection's existing allocation, and the separately
  // retired link (if any) for reports which can still arrive there.
  std::shared_ptr<MemoryGatewayV1> link;
  std::shared_ptr<const std::vector<Fact>> unbound;
  std::size_t unbound_count{};
  Word last_quote,barrier,receiver_ns;
  std::shared_ptr<const std::vector<Session::Route>> routes;
  CounterAccountV1 account;
  strategy_sim::StrategyIntentConfigV1 strategy;
  contracts::MarketReferenceV1 reference;
  Word cut,version,maximum,opening,margin,fee;
  CounterAuthorityV1::SettlementCut settlement;
  // Pin the identity of every observed row, even on a failed bind.
  // Only an independent receipt or our own sidecar may attest delivery.
  std::optional<std::size_t> observed_prefix;
  Word confirmed_through{};
  std::optional<CounterAuthorityV1::ReceiverRestart> receiver;
  std::vector<Identity> identities;
  std::shared_ptr<const CounterStrategyDirectoryV1> directory;
  std::shared_ptr<const CounterParentAllocationV1> parents;
  std::shared_ptr<const CounterParentAllocationV1::Projection> allocations;
  CounterTradeIdRuleV1 trade_id_rule;
  std::map<std::string,Word> extended;

  Grant(const Projection& model,const Session& session,
        std::shared_ptr<const CounterParentAllocationV1::Projection> splits)
      :last_quote(session.quote_base),barrier(session.quote_barrier),
       receiver_ns(model.a.receiver_barrier_ns),routes(session.routes),
       account(model.a.account),strategy(model.a.strategy),
       reference(model.a.reference),cut(model.a.cut),version(model.a.config_version),
       maximum(model.a.max_lots),opening(*model.a.opening.balance),
       margin(model.a.margin_per_lot),fee(*model.a.fee_per_lot),
       settlement(model.a.required_settlement),
       receiver(model.a.receiver_restart),
       directory(model.a.strategy_directory),parents(model.a.parent_allocation),
       allocations(std::move(splits)),trade_id_rule(model.a.trade_id_rule),
       extended(model.a.extended_trade_ids) {
    identities.reserve(model.routes.size());
    for (const auto& r:model.routes)
      identities.push_back({r.row->client,r.row->order_sys_id,r.row->status,r.row->filled});
  }

  bool prefix_matches(std::span<const Fact> next,Grant& replacement) const {
    if (observed_prefix) {
      if (!replacement.observed_prefix || next.size()<*observed_prefix) return false;
      const auto& initial=unbound ? *unbound : *link->facts;
      for (std::size_t i=0;i<*observed_prefix;++i)
        if (initial[i]!=next[i]) return false;
    }
    auto& confirmed=replacement.confirmed_through;
    confirmed=std::max(confirmed,confirmed_through);
    if (!link) return true;
    // The retired generation can still drain during a failed bind. At a
    // successful handoff this load separates its verified batches from
    // later, independent archival writes. Never wait on a sync in progress.
    const auto through=link->verified.load(std::memory_order_acquire);
    if (through>next.size() || through>link->facts->size()) return false;
    confirmed=std::max(confirmed,through);
    std::size_t i=unbound ? 0 : observed_prefix.value_or(0);
    for (;i<through && (*link->facts)[i].event_id;++i)
      if ((*link->facts)[i]!=next[i]) return false;
    if (i>=through) return true;
    // An abruptly lost receiver may never have copied the last commands.
    // No report can overtake them. Check the original FIFO order as well
    // as the separately reconciled venue economics and per-route identity.
    const auto pending=link->requests.pending();
    if (pending>link->issued || through-i>pending) return false;
    for (auto j=link->issued-pending;i<through;++j,++i)
      if (link->commands[j].fact()!=next[i]) return false;
    return true;
  }

  bool covered_by(const Projection& model,const Session& next,const Grant& replacement) const {
    const auto& a=model.a;
    // The checked ledger remains mandatory even after a failed final bind.
    if (receiver && (!a.receiver_restart ||
        receiver->device!=a.receiver_restart->device || receiver->inode!=a.receiver_restart->inode ||
        receiver->deployment_id!=a.receiver_restart->deployment_id ||
        receiver->previous_term>a.receiver_restart->previous_term)) return false;
    if (trade_id_rule!=a.trade_id_rule || bool(directory)!=bool(a.strategy_directory) ||
        (directory && *directory!=*a.strategy_directory)) return false;
    // The immutable plan and the verified fills below fix every integral
    // split. Only indivisible executions need an assignment by trade ID,
    // including a verified projection whose final receiver failed to bind.
    if (bool(parents)!=bool(replacement.parents) ||
        (parents && *parents!=*replacement.parents)) return false;
    if (allocations) {
      if (!replacement.allocations) return false;
      const auto& trades=replacement.allocations->trades;
      for (const auto& [id,shares]:allocations->trades) {
        const auto it=trades.find(id);
        if (it==trades.end() || it->second!=shares) return false;
      }
    }
    if (a.account!=account || a.strategy!=strategy || a.reference!=reference ||
        a.config_version!=version || a.max_lots!=maximum || a.opening.balance!=opening ||
        a.required_settlement!=settlement ||
        a.margin_per_lot!=margin || a.fee_per_lot!=fee || a.cut<cut ||
        a.last_quote<last_quote || a.quote_barrier<barrier ||
        identities.size()>model.routes.size()) return false;
    if (link && (a.last_quote<link->last_quote || a.quote_barrier<link->quote_barrier ||
                 link->conflict || link->disputed.load())) return false;
    for (const auto& [key,id]:extended) {
      const auto it=a.extended_trade_ids.find(key);
      if (it==a.extended_trade_ids.end() || it->second!=id) return false;
    }
    for (std::size_t i=0;i<identities.size();++i) {
      const auto& old=identities[i];
      const auto& row=*model.routes[i].row;
      if (old.client!=row.client || old.venue!=row.order_sys_id ||
          ((cut==a.cut || old.status!=State::Working) &&
           (old.status!=row.status || old.filled!=row.filled))) return false;
    }
    if (cut==a.cut && identities.size()!=model.routes.size()) return false;

    // The sender's own slots include commands still in transit. The receiver
    // might never have seen them. No command field can change after retirement.
    std::size_t count=0;
    for (const auto& route:*routes) {
      const auto& old=route.order;
      if (!old.submit.event_id) continue;
      if (count>=model.routes.size()) return false;
      const auto& r=model.routes[count++];
      if (old.submit!=r.submit || old.cancel_request_id!=r.cancel) return false;
      if (directory && !unbound && link) {
        const auto slot=old.submit.plan.order_id-directory->range().first_order;
        if (slot>=link->references.size() || link->references[slot]!=r.reference) return false;
      }
    }
    if (count!=model.routes.size()) return false;

    // Include reports published even after retire_gateway, whether the owner
    // applied them or not. Reconstructed source ordinals and event numbers
    // need not match, but the complete economic identity of each fill must.
    const auto matches=[&](const Fact& old) {
      if (!old.plan.risk_token || old.plan.risk_token>model.routes.size()) return false;
      const auto& r=model.routes[old.plan.risk_token-1];
      if (old.plan!=r.submit.plan || old.quote_sequence!=r.submit.quote_sequence ||
          (old.kind==Kind::Rejected)!=(r.row->status==State::Rejected) ||
          (old.kind==Kind::Cancelled && (r.row->status!=State::Cancelled ||
                                        old.cancel_request_id!=r.cancel))) return false;
      if (old.kind!=Kind::Fill) return true;
      const auto slot=next.executions.find({old.execution_id});
      if (!slot) return false;
      const auto& fill=next.reports[*slot];
      return fill.plan==old.plan && fill.lots==old.lots && fill.price_ticks==old.price_ticks;
    };
    for (std::size_t i=0;i<unbound_count;++i) {
      const auto& old=(*unbound)[i];
      if (old.source_sequence && !matches(old)) return false;
    }
    if (link) {
      const auto reports=link->published.load(std::memory_order_acquire);
      for (std::size_t i=0;i<reports;++i)
        if (!matches((*link->facts)[link->report_slots[i]])) return false;
    }
    return true;
  }
};

// Hold retirement across comparison and binding. If either fails, a late
// report can still arrive at the old receiver. Destruction of both endpoints
// also closes their publication streams but never erases the retained proof.
namespace {
struct Handoff {
  using Turn=MemoryGatewayV1::Turn;
  MemoryGatewayV1* link{};
  explicit Handoff(MemoryGatewayV1* prior) :link(prior) {}
  bool close() {
    if (!link) return true;
    auto retired=Turn::Retired;
    if (link->turn.compare_exchange_strong(retired,Turn::Closed)) return true;
    const bool gone=retired==Turn::Gone && !link->sender_alive.load();
    link=nullptr;
    return gone;
  }
  ~Handoff() {
    if (link) link->turn.store(Turn::Retired);
  }
};
} // namespace

// A blank endpoint lends its preallocated slots and indexes to the private
// reconstruction. Its atomic state and all authority remain at the endpoint.
// Unavailable endpoints still require a complete, independently retained cut.
struct SimulatedCounterV1::Staging {
  SimulatedCounterV1* target;
  SimulatedCounterV1 book;

  static void exchange(SimulatedCounterV1& a,SimulatedCounterV1& b) noexcept {
    const auto data=[](SimulatedCounterV1& c) {
      return std::tie(c.orders_,c.storage_,c.facts_,c.events_,c.executions_,c.plans_,
                      c.intents_,c.order_ids_,c.reservations_,c.tokens_,c.quotes_,
                      c.order_count_,c.fact_count_,c.last_source_,c.position_,c.reserved_,
                      c.quote_barrier_,c.receiver_ns_,c.gateway_);
    };
    auto left=data(a),right=data(b);
    left.swap(right);
  }

  Staging(const CounterAuthorityV1& a,SimulatedCounterV1* endpoint,std::size_t slots)
      :target(endpoint && endpoint->scope_==a.scope && endpoint->max_lots_==a.max_lots &&
              endpoint->reserve_blank(slots,slots*(a.strategy.lots+4)) ? endpoint : nullptr),
       book(target ? SimulatedCounterV1(a.scope,a.max_lots) :
            SimulatedCounterV1(a.scope,a.max_lots,std::max<std::size_t>(1,a.order_count),
                               std::max<std::size_t>(1,a.order_count*4+a.trade_count))) {
    if (target) {
      exchange(*target,book);
      book.state_.store(State::Open);
    }
  }

  void publish() noexcept {
    exchange(*target,book);
    target->state_.store(State::Open);
    target=nullptr;
  }

  ~Staging() {
    if (!target) return;
    // Never reuse dirty slots. An unpublished but verified grant can still
    // own them, even after a failed bind. Rebuild only on this cold error path.
    try {
      const auto orders=book.orders_.size(),facts=book.facts_.size();
      {
        SimulatedCounterV1 discard(book.scope_,book.max_lots_);
        exchange(discard,book);
      }
      SimulatedCounterV1 blank(book.scope_,book.max_lots_,orders,facts);
      exchange(*target,blank);
      target->state_.store(State::Open);
    } catch (const std::bad_alloc&) {
      target->state_.store(State::Invalid);
    }
  }
};

MemoryRecoveryV1 CounterRecoveryV1::restore(InMemoryExecutionV1& owner,
    const CounterSnapshotV1& q,MemorySidecarV1* local,SimulatedCounterV1* gateway,
    LeasedCounterV1* receiver) noexcept try {
  if (runtime::HotPathIoScopeV1::active() || !owner.on_owner_thread() ||
      !owner.healthy() || !owner.session_ || owner.session_->running) return Result::Unavailable;
  // Once a cold owner enters reconciliation it must never fall through
  // to an empty startup or a weaker recovery, including on allocation failure.
  struct Attempt {
    std::atomic<bool>& healthy;
    std::atomic<bool>& running;
    bool accepted{};
    ~Attempt() {
      if (!accepted) {
        healthy.store(false,std::memory_order_release);
        running.store(false,std::memory_order_release);
      }
    }
  } attempt{owner.healthy_,owner.session_->running};
  if (authority_.claimed_.test_and_set()) return Result::Claimed;
  // A handoff must never silently become an independent snapshot. Only
  // the endpoint path checks the preceding grant and its evolving bounds.
  if (sender_ && !gateway && !receiver) return Result::Unavailable;
  const auto& a=authority_;
  auto& session=*owner.session_;
  // An issuer-bound endpoint must not carry a second, private fee policy.
  if ((gateway && gateway->funding_) || q.account!=a.account || session.scope!=a.scope ||
      session.maximum!=a.max_lots || session.strategy!=a.strategy ||
      session.config_version!=a.config_version || a.reference!=owner.evaluator_.reference() ||
      a.reference.currency.code!=a.account.currency) return Result::ScopeMismatch;
  if (!covered(a,q)) return Result::Incomplete;
  if (bool(a.receiver_restart)!=bool(receiver) ||
      ((gateway || receiver) && !a.receiver_barrier_ns)) return Result::Incomplete;
  if (receiver) {
    if (gateway || !a.order_count) return Result::Unavailable;
    gateway=receiver->prepare(a);
    if (!gateway) return Result::Unavailable;
  }
  if (a.parent_allocation && gateway && !a.parent_continuation) return Result::Unavailable;
  session.dense=a.strategy_directory && a.strategy_directory->range().dense;
  if (session.dense && session.undersized_order) return Result::ScopeMismatch;
  session.query_only=!gateway && a.strategy_directory;
  // The surviving archive and local writer have different progress.
  // Reconcile their overlap exactly, then replay the longer prefix once.
  // Only the local file can advance this machine's delivered counter.
  auto prefix=local ? local->facts() : std::span<const Fact>{};
  if ((local && !local->healthy()) ||
      (a.minimum_local_delivery && (!local || prefix.size()<*a.minimum_local_delivery)))
    return Result::PrefixConflict;
  if (const auto& archive=a.confirmed_delivery) {
    if (archive->scope!=a.scope || archive->account!=a.account ||
        archive->retired_epoch!=a.retired_epoch || !archive->through ||
        archive->through!=archive->facts.size() ||
        archive->facts.data()==prefix.data()) return Result::PrefixConflict;
    const auto overlap=std::min(prefix.size(),archive->facts.size());
    if (!std::ranges::equal(prefix.first(overlap),archive->facts.first(overlap)))
      return Result::PrefixConflict;
    if (archive->facts.size()>prefix.size()) prefix=archive->facts;
  }
  if (a.order_count>owner.slots_.size() || a.trade_count>session.reports.size())
    return Result::Capacity;
  Projection model{a,{},{}};
  const auto joined=model.join(q,owner.slots_);
  if (joined!=Result::Ready) return joined;
  const auto allowance=budget(a,q,model.filled,model.working);
  if (!allowance) return Result::StateMismatch;
  SimulatedCounterV1::Staging staging(a,gateway,owner.slots_.size());
  auto& counter=staging.book;
  const bool supplied=local || a.confirmed_delivery.has_value();
  if (supplied && !model.prefix(counter,prefix)) return Result::PrefixConflict;
  if (!model.complete(counter,session.initial_event)) return Result::StateMismatch;
  cut_={a.account,a.cut,*q.position,*q.funds,*allowance};
  Allocation::Working working;
  if (a.strategy_directory) {
    std::vector<Allocation::Order> children;
    if (a.parent_allocation) children.reserve(model.routes.size());
    // Recompute the exact client number from the verified plan and the
    // externally echoed lane. Never infer a strategy from the economics.
    for (const auto& route:model.routes) {
      const auto& row=*route.row;
      const auto& key=row.client;
      const auto ref=route.reference;
      const auto& d=*a.strategy_directory;
      const auto strategy=d.lookup(key.front,key.session,ref);
      const auto index=(ref-d.range().first_ref)%d.range().strategy_count;
      const auto slot=route.submit.plan.order_id-d.range().first_order;
      if (!strategy || d.reference(route.submit,index,*strategy)!=ref ||
          !assignments_.emplace(key,Assignment{row.order_sys_id,*strategy,slot}).second)
        return Result::StateMismatch;
      if (a.parent_allocation)
        children.push_back({slot,*strategy,row.lots,row.filled,row.working,row.status,
                            key.order_ref,row.order_sys_id});
    }
    if (a.parent_allocation) {
      parents_=a.parent_allocation;
      std::span<const Allocation::Evidence> evidence;
      if (a.parent_fills) evidence=a.parent_fills->fills;
      auto projection=parents_->project_impl(children,q.trades,evidence,
                                             gateway ? &working : nullptr,&exact_partials_);
      if (!projection) return Result::StateMismatch;
      projection_=std::make_shared<const Allocation::Projection>(std::move(*projection));
    }
  }
  for (const auto& f:counter.facts()) if (f.kind==Kind::Fill) {
    const auto it=model.trades.find(f.execution_id);
    if (it==model.trades.end()) return Result::StateMismatch;
    const Assignment* owner_of_fill=nullptr;
    if (a.strategy_directory) {
      if (!f.plan.risk_token || f.plan.risk_token>model.routes.size()) return Result::StateMismatch;
      const auto& client=model.routes[f.plan.risk_token-1].row->client;
      const auto allocation=assignments_.find(client);
      if (allocation==assignments_.end() || allocation->second.venue!=it->second->order_sys_id)
        return Result::StateMismatch;
      owner_of_fill=&allocation->second;
    }
    if (!fills_.emplace(*it->second,Fill{f,owner_of_fill}).second) return Result::StateMismatch;
  }
  session.funded_submissions=std::min<Word>(*allowance,owner.slots_.size());
  session.restore_from_gateway=gateway!=nullptr;
  const auto result=local ? local->restore_owner(owner,counter,a.quote_barrier,a.last_quote) :
                            owner.recover(counter,{},a.quote_barrier,a.last_quote);
  if (result==Result::Ready && a.final_cancel_rejections) {
    for (const auto& r:model.routes) {
      if (!r.cancel || r.row->status!=State::Filled) continue;
      if (!owner.close_rejected_cancel(r.submit,r.cancel)) return Result::StateMismatch;
      // A flat position or a zero hold alone cannot prove the OMS left
      // cancel-pending. Check its public projection before issuing a grant.
      const auto& p=r.submit.plan;
      const auto hold=owner.state_.hold_view(p.tenant_id,p.reservation_id);
      if (!hold || hold->cancel_pending || hold->cancel_confirmed ||
          hold->cancel_request_id!=r.cancel || hold->lots || hold->cancelled_lots)
        return Result::StateMismatch;
    }
  }
  if (result==Result::Ready && gateway) {
    if (const auto& mandate=a.parent_continuation) {
      // Use the actual restored cursor. Sparse numbering also retires
      // potentially denied candidates. All runs were charged in full at
      // issue, so disjoint unused slots cannot spend any working lot.
      if (mandate->first_slot!=owner.next_slot_ || mandate->end_slot<mandate->first_slot ||
          mandate->end_slot>owner.slots_.size()) return Result::StateMismatch;
      for (auto i=mandate->first_slot;i<mandate->end_slot;) {
        const auto* run=parents_->child(i);
        if (!run) return Result::StateMismatch;
        i=run->slot+run->count;
      }
    }
    // A new login can reconcile historical instances, but may not mint
    // new references in another session's pre-issued interval.
    if (!sender_ || sender_->scope_!=a.scope ||
        (a.strategy_directory && !a.strategy_directory->session(a.login.front,a.login.session)))
      return Result::ScopeMismatch;
    if (a.strategy_directory) {
      // The same-session login watermark cannot prove coverage. A number
      // already in the next interval does, however, forbid reusing it.
      const auto& r=a.strategy_directory->range();
      Word high=0;
      for (const char c:a.login.maximum_ref) {
        if (c<'0' || c>'9') return Result::ScopeMismatch;
        high=10*high+(c-'0');
      }
      if (high>=r.first_ref+a.last_quote*r.stride()*r.strategy_count)
        return Result::ScopeMismatch;
    }
    std::unique_lock guard(sender_->lock_,std::try_to_lock);
    if (!guard || sender_->last_!=a.retired_epoch) return Result::Claimed;
    // The original controller and its local history may both be gone.
    // Cross-check the independent receipt before granting the first bind.
    // Keep it through failed final binds, including retries on this cut.
    if (const auto& rebuild=sender_->rebuild_) {
      if (!rebuild->retained || !rebuild->retained->confirmed)
        return Result::Incomplete;
      const auto& proof=*rebuild->retained;
      if (proof.scope!=a.scope || proof.account!=a.account ||
          proof.retired_epoch!=a.retired_epoch || proof.cut!=a.cut ||
          proof.strategy_binding!=a.issued_strategy_binding ||
          proof.parent_binding!=a.issued_parent_binding) return Result::ScopeMismatch;
      if (proof.last_quote!=a.last_quote || proof.quote_barrier!=a.quote_barrier ||
          proof.receiver_ns!=a.receiver_barrier_ns) return Result::StateMismatch;
      const auto archive=a.confirmed_delivery ? a.confirmed_delivery->facts : std::span<const Fact>{};
      if (!std::ranges::equal(*proof.confirmed,archive))
        return Result::PrefixConflict;
      if (proof.nonproportional.size()!=(projection_ ? projection_->trades.size() : 0))
        return Result::Incomplete;
      for (const auto& [id,split]:proof.nonproportional) {
        const auto assigned=projection_->trades.find(id);
        if (split.trade.trade_id!=id || !find_fill(split.trade) ||
            assigned==projection_->trades.end() || assigned->second!=split.shares)
          return Result::StateMismatch;
      }
    }
    const auto prior=sender_->current_;
    auto grant=std::make_shared<CounterSendFenceV1::Grant>(model,session,projection_);
    if (supplied) grant->observed_prefix=prefix.size();
    if (a.confirmed_delivery) grant->confirmed_through=a.confirmed_delivery->through;
    Handoff handoff(prior ? prior->link.get() : nullptr);
    if (!handoff.close()) return Result::Claimed;
    // An existing controller can already attest the claimed local rows.
    // A new one needs the independent originals, not just their count.
    if ((prior && !prior->prefix_matches(counter.facts().first(prefix.size()),*grant)) ||
        grant->confirmed_through<a.minimum_local_delivery.value_or(0)) return Result::PrefixConflict;
    if (prior && !prior->covered_by(model,session,*grant)) return Result::StateMismatch;
    // The issuer fixes which ledger to use. Only a successful acquisition
    // establishes a new minimum term. A failed guess must not advance it.
    if (grant->receiver)
      grant->receiver->previous_term=prior && prior->receiver ? prior->receiver->previous_term : 0;
    // Commit the verified lower bound first, without consuming the send
    // epoch. A bind failure or allocation failure cannot undo accounting.
    grant->unbound=counter.storage_;
    grant->unbound_count=counter.facts().size();
    // A failed publication must not lose a clock already verified on
    // this cut. The retired receiver may also have observed a later tick
    // without seeing another quote, order or report.
    if (prior) {
      grant->link=prior->link;
      grant->receiver_ns=std::max(grant->receiver_ns,prior->receiver_ns);
      if (grant->link) grant->receiver_ns=std::max(grant->receiver_ns,
          grant->link->receiver_ns.load(std::memory_order_acquire));
    }
    if (receiver) grant->receiver_ns=std::max(grant->receiver_ns,receiver->observed_receiver_ns_);
    sender_->current_=grant;
    std::vector<Word> references;
    if (a.strategy_directory) {
      references.resize(owner.slots_.size());
      for (const auto& route:model.routes) {
        const auto slot=route.submit.plan.order_id-a.strategy_directory->range().first_order;
        if (slot>=references.size() || references[slot]) return Result::StateMismatch;
        references[slot]=route.reference;
      }
    }
    if (!staging.target) return Result::Unavailable;
    counter.observe(grant->receiver_ns);
    const auto permit=owner.connect_gateway(counter,true,a.strategy_directory,std::move(references),parents_);
    if (!permit) return Result::Unavailable;
    if (a.parent_continuation) {
      session.gateway->parent_end=a.parent_continuation->end_slot;
      session.gateway->working_parents=std::move(working);
    }
    staging.publish();
    if (receiver) {
      auto channel=receiver->recover(a);
      if (!channel) return Result::Unavailable;
      grant->receiver->previous_term=a.receiver_restart->previous_term+1;
      channel_.emplace(std::move(*channel));
    }
    permit_=permit;
    sender_->last_=a.exclusive_epoch;
    sender_->rebuild_.reset();
    grant->link=session.gateway;
    handoff.link=nullptr;
    grant->unbound.reset();
    grant->unbound_count=0;
  }
  owner_id_=owner.session_id();
  attempt.accepted=result==Result::Ready;
  // Publish the complete handoff only after the last fallible bind. A
  // concurrently polling sidecar must never consume a failed projection.
  if (attempt.accepted) session.running.store(true,std::memory_order_release);
  ready_.store(attempt.accepted);
  return result;
} catch (const std::bad_alloc&) {
  return Result::Capacity;
}

InMemoryExecutionStatusV1 CounterRecoveryV1::replay_fill(InMemoryExecutionV1& owner,
    const CounterAccountV1& account,const CounterTradeV1& trade) const noexcept {
  using Status=InMemoryExecutionStatusV1;
  if (!owner.on_owner_thread()) return Status::WrongThread;
  if (!ready_.load() || owner.session_id()!=owner_id_) return Status::Unavailable;
  const auto fact=known_fill(account,trade);
  if (fact) return owner.try_report(owner.session_->scope,*fact);
  // This entry point is only for a purported replay at or below the
  // closed cut. A new execution above the cut uses the live report path.
  if (auto* link=owner.session_->gateway.get()) {
    // Only this owner can retire an active sender. Once retired, recording
    // new evidence must exclude both a final report and a cold handoff.
    using Turn=MemoryGatewayV1::Turn;
    auto turn=Turn::Retired;
    const bool retired=link->turn.compare_exchange_strong(turn,Turn::FinalReport);
    if (!retired && (turn==Turn::Closed || turn==Turn::FinalReport))
      return Status::Unavailable;
    link->disputed.store(true);
    if (retired) link->turn.store(Turn::Retired);
  }
  owner.session_->isolated=true;
  return Status::ReconcileRequired;
}

const CounterAccountCutV1* CounterRecoveryV1::account_cut(
    const CounterAccountV1& account) const noexcept {
  return ready_.load() && account==cut_.account ? &cut_ : nullptr;
}

const CounterParentAllocationV1::State* CounterRecoveryV1::parent_state(
    const CounterAccountV1& account,Word id) const noexcept {
  if (!account_cut(account) || !projection_) return nullptr;
  const auto it=projection_->parents.find(id);
  return it==projection_->parents.end() ? nullptr : &it->second;
}

std::span<const CounterParentAllocationV1::Share> CounterRecoveryV1::allocations_for_order(
    const CounterAccountV1& account,const CounterClientKeyV1& client,
    const std::string& order_sys_id) const noexcept {
  if (!account_cut(account) || !projection_) return {};
  const auto it=assignments_.find(client);
  if (it==assignments_.end() || it->second.venue!=order_sys_id) return {};
  const auto* child=parents_->child(it->second.slot);
  if (!child) return {};
  return child->shares;
}

const CounterRecoveryV1::Fill* CounterRecoveryV1::find_fill(const CounterTradeV1& trade) const noexcept {
  const auto found=fills_.find(trade);
  return found!=fills_.end() && found->first==trade ? &found->second : nullptr;
}

std::span<const CounterParentAllocationV1::Share> CounterRecoveryV1::allocations_for_trade(
    const CounterAccountV1& account,const CounterTradeV1& trade) const noexcept {
  if (!account_cut(account) || !projection_) return {};
  const auto* fill=find_fill(trade);
  if (!fill || !fill->assignment) return {};
  const auto* child=parents_->child(fill->assignment->slot);
  if (!child) return {};
  if (trade.lots==fill->fact.plan.lots) return child->shares;
  const auto exact=exact_partials_.find({child->slot,trade.lots});
  if (exact!=exact_partials_.end()) return exact->second;
  const auto found=projection_->trades.find(trade.trade_id);
  if (found==projection_->trades.end()) return {};
  return found->second;
}

std::optional<CounterStrategyInstanceV1> CounterRecoveryV1::strategy_for_order(
    const CounterAccountV1& account,const CounterClientKeyV1& client,
    const std::string& order_sys_id) const noexcept {
  if (!account_cut(account) || projection_) return {};
  const auto found=assignments_.find(client);
  if (found==assignments_.end() || found->second.venue!=order_sys_id) return {};
  return found->second.strategy;
}

std::optional<CounterStrategyInstanceV1> CounterRecoveryV1::strategy_for_trade(
    const CounterAccountV1& account,const CounterTradeV1& trade) const noexcept {
  if (!account_cut(account) || projection_) return {};
  const auto* fill=find_fill(trade);
  if (!fill || !fill->assignment) return {};
  return fill->assignment->strategy;
}

std::optional<MemoryRouteFactV1> CounterRecoveryV1::known_fill(
    const CounterAccountV1& account,const CounterTradeV1& trade) const noexcept {
  if (!account_cut(account)) return {};
  if (const auto* fill=find_fill(trade)) return fill->fact;
  return {};
}
} // namespace gtrader::execution_projection

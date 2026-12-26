#pragma once
#include "scene_v2.hpp"
#include <type_traits>

namespace {
// One instance per receiver and generation. Command IDs and the two source
// sequences are separate namespaces. Replays must not spend another sequence.
struct Lifecycle {
  U source{1},corrections{},reports{},duplicates{},cancelled{},rejected{},
    cancel_refused{},late{},replaced{},reversed{};
};

namespace lifecycle {
using Kind=MemoryRouteKindV1;
using Dispatch=CounterDispatchV1;
using Revision=execution::ExecutionCorrectionV2;
using Change=execution::CorrectionKindV2;

// The simulation's independent correction producer revises a provisional
// execution at 100 to 99. The receiver keeps its original immutable report.
Revision replacement(const BusinessPartitionV1& p,const Fact& fill,U sequence) {
  const auto& s=p.scope;
  const auto& plan=fill.plan;
  return {sequence,s.tenant_id,s.venue_id,p.correction_producer,p.correction_epoch,
      sequence,sequence,fill.event_id,{s.tenant_id,s.venue_id,s.venue_session_id,fill.execution_id},
      0,1,Change::Replace,{s.tenant_id,p.correction_producer,s.partition_key,p.correction_epoch,sequence},
      {s.tenant_id,s.producer_id,s.partition_key,s.epoch,fill.event_id},
      contracts::ReplacementTradeV2{s.account_id,s.instrument_id,plan.side,plan.order_id,
                                    plan.order_revision,fill.lots,99}};
}

template<class Observer>
struct Response {
  S& owner;
  End& venue;
  const End::Channel& channel;
  U term;
  const BusinessPartitionV1& binding;
  S::Handle handle;
  const Fact& order;
  U now;
  Lifecycle& state;
  Observer& observe;

  Fact report(Kind kind,U lots=0,std::int64_t price=0,U cancel=0) {
    const auto n=++state.source;
    const Fact f{0,kind,order.plan,order.quote_sequence,n,n,kind==Kind::Fill ? n : 0,
                 cancel,lots,price};
    require(venue.try_report(binding.scope,f)==Dispatch::Applied,"counter report");
    require(owner.report(handle,binding.scope,f,now)==B::Reported,"owner report");
    ++state.reports;
    if (kind==Kind::Rejected) ++state.rejected;
    observe(f);
    return f;
  }

  void duplicate(const Fact& f) {
    require(venue.try_report(binding.scope,f)==Dispatch::Replay &&
            owner.report(handle,binding.scope,f,now)==B::Replay,"report replay");
    ++state.duplicates;
  }

  void cancel_one() {
    const auto id=UINT64_MAX-handle.order;
    Fact command{};
    require(owner.cancel(handle,id,now,command)==B::CancelRequested &&
            command.plan==order.plan && command.kind==Kind::CancelRequest &&
            venue.try_command(channel,term,binding.scope,command,{},now)==Dispatch::Applied,
            "cancel residual");
    observe(command);
    report(Kind::Cancelled,1,0,id);
    ++state.cancelled;
  }

  Revision replace(const Fact& f) {
    const auto revision=replacement(binding,f,++state.corrections);
    require(owner.correct(handle,revision,now)==B::Corrected &&
            owner.correct(handle,revision,now)==B::Replay,"price correction");
    if constexpr (std::is_invocable_v<Observer&,const Revision&>) observe(revision);
    ++state.replaced;
    return revision;
  }
};
} // namespace lifecycle

// All reports in one turn may share the same simulation instant. Only a
// matched duplicate bypasses observation and publication. No owner-side I/O.
template<class Observer>
void mixed_report(S& owner,End& venue,const End::Channel& channel,U term,
                  const BusinessPartitionV1& binding,S::Handle handle,const Fact& order,
                  U now,U index,Lifecycle& state,Observer&& observe) {
  using Kind=lifecycle::Kind;
  require(order.kind==Kind::Submit && order.plan.lots==2 &&
          order.plan.side==contracts::Side::Buy && order.plan.limit_price_ticks==100,
          "mixed order shape");
  lifecycle::Response action{owner,venue,channel,term,binding,handle,order,now,state,observe};
  switch (index%6) {
    case 0:
      action.report(Kind::Fill,2,99);
      break;
    case 1:
      action.report(Kind::Accepted);
      action.report(Kind::Fill,1,99);
      action.cancel_one();
      // A cancel confirmation leaves a conservative hold. A late execution
      // can consume it exactly once, even after the next generation starts.
      action.report(Kind::Fill,1,99);
      ++state.late;
      break;
    case 2:
      action.report(Kind::Fill,1,99);
      action.report(Kind::Fill,1,99);
      break;
    case 3: {
      action.report(Kind::Accepted);
      action.report(Kind::Fill,2,99);
      // Local refusal after a full fill. No fabricated venue cancel ACK.
      Fact out{};
      require(owner.cancel(handle,UINT64_MAX-handle.order,now,out)==B::Refused &&
              out==Fact{},"cancel after fill");
      ++state.cancel_refused;
      break;
    }
    case 4:
      action.duplicate(action.report(Kind::Fill,2,99));
      break;
    case 5:
      action.replace(action.report(Kind::Fill,2,100));
      break;
  }
}

// Cold simulation oracle. Read only the revoked receiver streams, the known
// tariff and the configured correction rule. No owner or replay balance may
// be used to construct the expected result. An incomplete order cannot pass
// as final simply because the receiver released its reservation.
void mixed_proof(const Config& c,std::span<const R::Funding> funding,U tip,
                 std::span<const End::History> histories,std::vector<R::AccountCut>& accounts,
                 std::vector<R::PositionCut>& positions,std::vector<R::OrderCut>& orders) {
  using Kind=lifecycle::Kind;
  require(histories.size()==c.partitions.size() && accounts.empty() && positions.empty() &&
          orders.empty() && !histories.empty() && tip,"proof scope");
  struct Account { U lots{},limit{}; };
  std::map<U,Account> totals;
  std::map<std::array<U,3>,std::int64_t> holdings;
  for (U k=0;k<histories.size();++k) {
    const auto& p=c.partitions[k];
    const auto& s=p.scope;
    const auto& history=histories[k];
    const auto& cut=history.cut;
    require(cut.scope==s && cut.term && !cut.isolated && !cut.reserved &&
            cut.orders==p.strategy.max_sequence && cut.position>=0 &&
            p.strategy.side==contracts::Side::Buy && (p.strategy.lots==1 || p.strategy.lots==2),
            "counter scope or finality");
    U source=1,submitted=0,lots=0;
    const auto first=orders.size();
    for (const auto& f:history.facts()) {
      const auto& plan=f.plan;
      require(valid_memory_route_fact_v1(f,s,0,source+1) &&
              plan.side==p.strategy.side && plan.lots==p.strategy.lots &&
              plan.limit_price_ticks==p.strategy.threshold_ticks &&
              plan.intent_id==p.strategy.intent_id_base+f.quote_sequence,
              "counter fact identity");
      if (f.source_sequence) ++source;
      if (f.kind==Kind::Submit) {
        require(f.quote_sequence==++submitted,"noncontiguous submission");
        orders.push_back({s.account_id,s.venue_id,s.instrument_id,plan.order_id,
                          plan.reservation_id,plan.intent_id,{}});
        orders.back().balance.sent=true;
        continue;
      }
      require(f.quote_sequence<=submitted,"report without order");
      auto& order=orders[first+f.quote_sequence-1];
      auto& b=order.balance;
      require(order.order==plan.order_id && order.reservation==plan.reservation_id &&
              b.external<plan.lots,"counter order link");
      switch (f.kind) {
        case Kind::Accepted:
          b.accepted=true;
          break;
        case Kind::CancelRequest:
          b.cancel_id=f.cancel_request_id;
          break;
        case Kind::Cancelled:
          require(b.cancel_id==f.cancel_request_id && f.lots==plan.lots-b.external,
                  "cancel quantity");
          b.cancelled=true;
          break;
        case Kind::Fill:
          require(f.lots<=plan.lots-b.external &&
                  (f.price_ticks==99 || (plan.lots==2 && f.lots==2 && f.price_ticks==100)),
                  "unexpected execution");
          b.external+=f.lots;
          b.position+=std::int64_t(f.lots);
          b.notional_ticks+=99*f.lots;
          lots+=f.lots;
          break;
        default:
          throw std::runtime_error("unresolved receiver outcome");
      }
    }
    require(submitted==cut.orders && lots==submitted*p.strategy.lots &&
            lots==U(cut.position),"incomplete receiver orders");
    auto& a=totals[s.account_id];
    require(!a.limit || a.limit==p.limit,"account limit conflict");
    a.limit=p.limit;
    a.lots+=lots;
    holdings[{s.account_id,s.venue_id,s.instrument_id}]+=cut.position;
  }
  for (const auto& [key,value]:holdings)
    positions.push_back({key[0],key[1],key[2],value});
  for (const auto& f:funding) {
    auto row=totals.extract(f.account);
    require(!row.empty() && f.group==c.group,"missing or duplicate funding");
    const auto [lots,limit]=row.mapped();
    require(f.margin_per_lot && (!lots || (f.fee_per_lot<=f.opening_balance/lots &&
            f.margin_per_lot<=f.opening_balance/lots-f.fee_per_lot)),"funding exhausted");
    const auto fee=lots*f.fee_per_lot,margin=lots*f.margin_per_lot;
    accounts.push_back({f,{tip,lots,0,f.opening_balance-fee,f.opening_balance-fee-margin,
                         margin,0,fee,0},limit});
  }
  require(totals.empty(),"missing account");
}

// The venue has filled, but that report has not reached the owner yet.
// A command refusal is not an order rejection or a cancellation receipt.
// Stop the route and preserve the unresolved hold without another send.
void cancel_race(const Path& dir) {
  auto c=initial();
  auto& p=c.partitions.front();
  p.scope.account_id=p.strategy.account=p.reference.book.account_id=30;
  p.strategy.lots=2;
  p.strategy.max_sequence=2;
  const auto& s=p.scope;
  const R::Funding funding{c.group,30,p.reference.currency,10000,100,2};
  auto owner=S::start(c,{c.group,s.trading_day,1,100},{2,1ULL<<24,18,1},
                      {&funding,1},dir/"cancel-race");
  End venue(s,p.limit,1,6);
  const auto channel=venue.activate(venue.cut().value(),1,0,1);
  require(owner && channel,"cancel race setup");
  S::Handle handle{};
  Fact order{},cancel{};
  const Quote quote{p.strategy.source,1,7,99,101,102,{2,1,20241128},98,99,2,4};
  {
    runtime::HotPathIoScopeV1 hot;
    require(owner->quote(0,quote,103,103,handle)==B::Reserved &&
            owner->submit(handle,104,order)==B::Submitted &&
            venue.try_command(*channel,1,s,order,{101,102,103,p.strategy.max_age_ns},104)
                ==CounterDispatchV1::Applied,"cancel race submit");
    const Fact fill{0,MemoryRouteKindV1::Fill,order.plan,1,2,701,501,0,2,99};
    require(venue.try_report(s,fill)==CounterDispatchV1::Applied &&
            owner->cancel(handle,950,105,cancel)==B::CancelRequested &&
            venue.try_command(*channel,1,s,cancel,{},105)==CounterDispatchV1::Rejected,
            "venue must refuse cancel after fill");
    require(owner->revoke(0,106)==B::Revoked &&
            owner->cancel(handle,950,107,cancel)==B::Replay && cancel==Fact{} &&
            owner->cancel(handle,951,107,cancel)==B::Refused && cancel==Fact{},
            "no repeat cancel");
  }
  require(venue.revoke(*channel),"cancel race revoke");
  const auto cut=venue.cut();
  const auto cash=owner->exposure(30);
  require(cut && cut->isolated && cut->facts==2 && cut->position==2 && !venue.history() &&
          cash && cash->held==2 && !cash->filled && cash->available==9796 &&
          owner->position(30,7,99)==0,"isolated cancel result must remain frozen");
  std::cout<<"cancel_dispatch_rejected=1 isolated=1 pending_lots="<<cash->held<<'\n';
}

// A separate, deliberately non-retirable cut. Keep a genuine rejection,
// a cancelled residual and a reversed trade frozen. Combines both sides
// of an internal match with the only residual sent to the receiver.
void exercise_lifecycle(const Path& dir) {
  using Kind=lifecycle::Kind;
  cancel_race(dir);
  auto c=initial();
  c.policy={5,{{1,10,20,7,99}}};
  c.active_slots=6;
  auto& buy=c.partitions.front();
  auto seller=buy;
  buy.strategy.lots=2;
  buy.limit=6;
  buy.strategy.max_sequence=buy.order_capacity=5;
  buy.correction_capacity=2;
  seller.scope.account_id=seller.strategy.account=seller.reference.book.account_id=20;
  seller.scope.partition_key=8;
  seller.strategy.intent_id_base=200;
  seller.strategy.side=contracts::Side::Sell;
  seller.strategy.threshold_ticks=98;
  ++seller.order;
  ++seller.reservation;
  ++seller.plan;
  c.partitions.push_back(seller);
  const auto& p=c.partitions[0];
  const auto day=p.scope.trading_day;
  const std::array terms{R::Funding{c.group,10,p.reference.currency,10000,100,2},
                         R::Funding{c.group,20,seller.reference.currency,10000,100,2}};
  auto owner=S::start(c,{c.group,day,1,100},{2,1ULL<<24,18,8},terms,dir/"primary");
  End venue(p.scope,p.limit,4,24),idle(seller.scope,seller.limit,1,6);
  const auto channel=venue.activate(venue.cut().value(),1,0,1);
  const auto other=idle.activate(idle.cut().value(),1,0,1);
  require(owner && channel && other,"lifecycle setup");
  const auto quote=[&](U seq) {
    return Quote{p.strategy.source,seq,7,99,100+10*seq,101+10*seq,
                 {2,1,std::uint32_t(day)},98,99,2,4};
  };
  const InternalPairV1 pair{95,12,1,5,11,1,99,{902,802,700,200,100,802},
                                               {903,803,701,201,201,803}};
  Lifecycle state;
  auto observe=[](const Fact&) {};
  for (U seq=1;seq<=4;++seq) {
    const auto q=quote(seq);
    const auto now=q.receive_time_ns+1;
    runtime::HotPathIoScopeV1 hot;
    S::Handle h{};
    require(owner->quote(0,q,now,now,h)==B::Reserved,"buyer reservation");
    Fact command{};
    if (seq==1) {
      S::Handle peer{};
      require(owner->quote(1,q,now,now,peer)==B::Reserved &&
              owner->confirm(h,peer,pair,now)==B::Matched &&
              owner->confirm(h,peer,pair,now)==B::Replay &&
              owner->submit(peer,now,command)==B::Refused && command==Fact{},
              "internal match and seller finality");
    }
    require(owner->submit(h,now,command)==B::Submitted && command.lots==(seq==1 ? 1u : 2u) &&
            venue.try_command(*channel,1,p.scope,command,
                {q.exchange_time_ns,q.receive_time_ns,now,p.strategy.max_age_ns},now)
                ==lifecycle::Dispatch::Applied,"residual dispatch");
    lifecycle::Response action{*owner,venue,*channel,U{1},p,h,command,now,state,observe};
    if (seq==1) {
      action.report(Kind::Fill,1,99);
    } else if (seq==2) {
      action.duplicate(action.report(Kind::Rejected));
      require(owner->exposure(10)->held==2,"rejection hold");
    } else if (seq==3) {
      action.report(Kind::Fill,1,99);
      action.cancel_one();
      require(owner->exposure(10)->held==3,"cancel hold");
    } else {
      auto reverse=action.replace(action.report(Kind::Fill,2,100));
      reverse.kind=lifecycle::Change::Reverse;
      reverse.replacement.reset();
      reverse.predecessor_revision=1;
      reverse.revision=2;
      reverse.source_key.event_id=reverse.source_event_id=
          reverse.producer_sequence=reverse.correction_id=++state.corrections;
      require(owner->correct(h,reverse,now)==B::Corrected &&
              owner->correct(h,reverse,now)==B::Replay,"reverse corrected trade");
      ++state.reversed;
    }
  }
  S::Handle blocked{};
  const auto cash=owner->exposure(10);
  require(cash && cash->held==5 && cash->filled==3 && cash->available==9184 &&
          owner->position(10,7,99)==3 && owner->position(20,7,99)==-1 &&
          owner->quote(0,quote(5),152,152,blocked)==B::Observed && blocked==S::Handle{},
          "frozen capacity cannot admit");
  require(venue.revoke(*channel) && idle.revoke(*other),"lifecycle revoke");
  const std::array evidence{venue.history().value(),idle.history().value()};
  require(evidence[0].cut.position==4 && evidence[0].cut.orders==4 &&
          !evidence[0].cut.reserved && !evidence[1].cut.facts,"external residual history");
  auto source=owner->source(c.group.generation).value();
  std::async(std::launch::async,[&] {
    const auto tip=source.progress().published;
    const auto local=source.copy(dir/"local"),origin=source.copy(dir/"origin");
    require(local && origin && tip==origin->cut.attempted,"frozen archive");
    R::BudgetPool pool(1ULL<<23);
    auto replay=source.verify(dir/"local",*local,tip,pool);
    require(bool(replay),"frozen archive verification");
    replay->advance(UINT64_MAX);
    // Independent fixture values include internal legs and the effective
    // correction chain. A zero working balance at the venue cannot clear OMS.
    std::array accounts{R::AccountCut{terms[0],{tip,3,5,9994,9184,300,500,6,10},1},
                        R::AccountCut{terms[1],{tip,1,0,9998,9898,100,0,2,0},seller.limit}};
    const std::array positions{R::PositionCut{10,7,99,3},R::PositionCut{20,7,99,-1}};
    const std::array orders{
        R::OrderCut{10,7,99,902,802,100,{1,1,0,198,0,2,true}},
        R::OrderCut{20,7,99,903,803,201,{1,0,0,99,0,-1}},
        R::OrderCut{10,7,99,904,804,101,{0,0,2,0,0,0,true,false,false,true}},
        R::OrderCut{10,7,99,905,805,102,{0,1,1,99,UINT64_MAX-905,1,true,false,true}},
        R::OrderCut{10,7,99,906,806,103,{0,0,2,0,0,0,true}}};
    R::Reconciliation proof{*origin,c.group.generation,day,accounts,positions,orders,evidence};
    require(replay->reconcile(proof).complete,"frozen lifecycle reconciliation");
    accounts[0].cash.working_lots=0;
    require(!replay->reconcile(proof).complete,"missing freeze accepted");
  }).get();
  std::cout<<"internal_lots=1 residual_sent=1 rejected="<<state.rejected
           <<" cancelled="<<state.cancelled<<" replaced="<<state.replaced
           <<" reversed="<<state.reversed<<" frozen_lots="<<cash->held
           <<" reconciled=1 retired=0\n";
}
} // namespace

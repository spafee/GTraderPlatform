#include "memory_business_internal.hpp"
#include <gtrader/gateway_sim/simulated_fill_v1.hpp>
#include <set>
#include <map>

namespace gtrader::execution_projection {
using namespace business;
using namespace trading_sim;
using Group=MemoryBusinessGroupV1;
using Step=BusinessStepV1;
using Kind=MemoryRouteKindV1;
using Side=contracts::Side;

bool BusinessGroupConfigV1::operator==(const BusinessGroupConfigV1& o) const {
  return group==o.group && partitions==o.partitions && policy.version==o.policy.version &&
      std::ranges::equal(policy.permitted_pairs,o.policy.permitted_pairs,[](const auto& a,const auto& b){
        return a.tenant_id==b.tenant_id && a.account_a==b.account_a && a.account_b==b.account_b &&
               a.venue_id==b.venue_id && a.instrument_id==b.instrument_id;
      }) && price.venue_id==o.price.venue_id && price.instrument_id==o.price.instrument_id &&
      price.price_ticks==o.price.price_ticks && price.snapshot_id==o.price.snapshot_id &&
      price.approved_policy_version==o.price.approved_policy_version &&
      internal_producer==o.internal_producer && internal_epoch==o.internal_epoch &&
      internal_session==o.internal_session;
}

Group::MemoryBusinessGroupV1(BusinessGroupConfigV1 c)
    :history_(std::make_unique<History>(std::move(c))) {}
Group::~MemoryBusinessGroupV1()=default;

bool Group::initialize() {
  const auto& c=history_->config;
  const auto count=c.partitions.size();
  if (!c.group.valid() || !count || count>262144 || c.policy.permitted_pairs.size()>1024) return false;
  day_=c.partitions.front().scope.trading_day;
  strategies_=count;
  std::set<U> orders,plans,holds;
  std::map<U,U> limits,intents;
  std::map<std::tuple<U,U,U>,std::pair<U,U>> feeds;
  U quote_capacity=0;
  std::map<std::tuple<U,U,U>,std::pair<U,bool>> streams;
  auto stream=[&](U producer,U partition,U epoch,bool correction)->std::optional<U> {
    const auto [it,fresh]=streams.try_emplace({producer,partition,epoch},streams.size(),correction);
    if (fresh) source_next_.push_back(correction ? 1 : 2);
    if (it->second.second!=correction) return {};
    return it->second.first;
  };
  accounts_=runtime::FixedIndexV1<1>(count);
  instruments_=runtime::FixedIndexV1<3>(count);
  reserved_.resize(count);
  positions_.resize(count);
  U slots=count;
  std::size_t capacity=1;
  for (const auto& p:c.partitions) {
    const auto& s=p.scope;
    const auto& q=p.strategy;
    if (!s.tenant_id || s.tenant_id!=c.group.tenant || s.trading_day!=day_ ||
        !contracts::TradingDayV1{p.reference.calendar.id,p.reference.calendar.revision,
                                std::uint32_t(day_)}.valid() || day_>UINT32_MAX ||
        q.source!=strategy_sim::QuoteSourceV1{s.tenant_id,s.feed_id,s.feed_partition,s.feed_epoch} ||
        q.account!=s.account_id || q.venue!=s.venue_id || q.instrument!=s.instrument_id ||
        q.book!=s.book_id || !s.venue_session_id || !s.producer_id || !s.partition_key || !s.epoch ||
        !p.order || !p.revision || !p.reservation || !p.plan || !p.limit ||
        !p.correction_producer || !p.correction_epoch || !p.correction_capacity ||
        q.max_sequence>65536 || q.lots>32767 || p.correction_capacity>32767 ||
        q.lots*(1+p.correction_capacity)+p.correction_capacity>=65536 ||
        !orders.insert(p.order).second ||
        !plans.insert(p.plan).second || !holds.insert(p.reservation).second ||
        !q.max_sequence || p.order_capacity>q.max_sequence ||
        (c.internal_session && c.internal_session==s.venue_session_id) ||
        c.internal_producer==s.producer_id || c.internal_producer==p.correction_producer) return false;
    if (p.promotion && (p.promotion->manifest.stage!=runtime::PluginRolloutStageV1::PromotionCandidate ||
        !p.promotion->manifest.generation || p.promotion->manifest.last_sequence>q.max_sequence ||
        std::ranges::all_of(p.promotion->approval_digest,[](auto x){return !x;}))) return false;
    if (q.intent_id_base>UINT64_MAX-q.max_sequence) return false;
    const auto [range,unique]=intents.emplace(q.intent_id_base,q.intent_id_base+q.max_sequence);
    if (!unique || (range!=intents.begin() && std::prev(range)->second>range->first) ||
        (std::next(range)!=intents.end() && range->second>std::next(range)->first)) return false;
    const auto [feed,inserted]=feeds.try_emplace({s.feed_id,s.feed_partition,s.feed_epoch},
                                                 s.venue_id,s.instrument_id);
    if (!inserted && feed->second!=std::pair{s.venue_id,s.instrument_id}) return false;
    quote_capacity+=q.max_sequence;
    const auto parents=p.order_capacity ? p.order_capacity : q.max_sequence;
    capacity+=q.max_sequence+parents*(q.lots*(1+p.correction_capacity)+p.correction_capacity+8);
    if (capacity>262144) return false;
    slots+=parents-1;
    const auto [limit,fresh]=limits.emplace(s.account_id,p.limit);
    if (limit->second!=p.limit) return false;
    if (fresh && !accounts_.insert({s.account_id},accounts_.size())) return false;
    const runtime::FixedIndexV1<3>::Key key{s.account_id,s.venue_id,s.instrument_id};
    if (!instruments_.find(key) && !instruments_.insert(key,instruments_.size())) return false;
  }
  // Allocate deterministic IDs above all caller-supplied first IDs. Stable
  // locations retain old reports and corrections after the next admission.
  U next_order=*orders.rbegin(),next_plan=*plans.rbegin(),next_hold=*holds.rbegin();
  if (std::max({next_order,next_plan,next_hold})>=UINT64_MAX-(slots-count)) return false;
  lanes_.resize(slots);
  orders_=runtime::FixedIndexV1<1>(slots);
  cancel_ids_=runtime::FixedIndexV1<1>(2*slots);
  U extra=count;
  for (U root=0;root<count;++root) {
    auto p=c.partitions[root];
    const auto& s=p.scope;
    const auto reports=stream(s.producer_id,s.partition_key,s.epoch,false);
    const auto corrections=stream(p.correction_producer,s.partition_key,p.correction_epoch,true);
    if (!reports || !corrections) return false;
    const auto parents=p.order_capacity ? p.order_capacity : p.strategy.max_sequence;
    const auto first_extra=extra;
    for (U n=0;n<parents;++n) {
      const U lane=n ? extra++ : root;
      if (n) {
        p.order=++next_order;
        p.plan=++next_plan;
        p.reservation=++next_hold;
      }
      auto l=std::make_unique<Partition>(p);
      l->root=root;
      l->extra=first_extra;
      l->account=*accounts_.find({s.account_id});
      l->instrument=*instruments_.find({s.account_id,s.venue_id,s.instrument_id});
      l->reports_source=*reports;
      l->corrections_source=*corrections;
      if ((!n && !l->evaluator.preallocate_history()) ||
          !orders_.insert({p.order},lane) || !cancel_ids_.insert({p.plan},0) ||
          !l->oms.preload_limit({s.tenant_id,s.account_id,s.instrument_id},p.limit) ||
          !l->oms.preload_order({s.tenant_id,p.order,p.revision,s.account_id,s.venue_id,
                                 s.instrument_id,p.strategy.lots,p.strategy.side}) || !l->oms.seal()) return false;
      lanes_[lane]=std::move(l);
    }
  }
  quotes_=runtime::FixedIndexV1<4>(quote_capacity);
  source_sequences_=runtime::FixedIndexV1<2>(capacity);
  source_events_=runtime::FixedIndexV1<2>(capacity);
  executions_=runtime::FixedIndexV1<3>(capacity);
  corrections_=runtime::FixedIndexV1<3>(capacity);
  acknowledgements_=runtime::FixedIndexV1<3>(slots);
  pair_events_=runtime::FixedIndexV1<1>(slots);
  pair_executions_=runtime::FixedIndexV1<1>(slots);
  pairs_.resize(slots);
  history_->rows.reserve(capacity);
  const auto pins=header(c);
  header_rows_=pins.size();
  writer_=std::make_unique<Writer>(c.group,capacity+header_rows_);
  U id=0;
  for (const auto& row:pins) {
    ++id;
    if (!writer_->recorder.record({id,c.group.tenant,c.group.partition,c.group.generation,id,0,0,1},
                                   0,0,row.input,row.result)) return false;
  }
  return !writer_->recorder.cut().first_loss;
}

std::optional<U> Group::order_lane(Word strategy,Word ordinal) const {
  if (!on_owner() || strategy>=strategies_ || ordinal>=lanes_[strategy]->opened) return {};
  return ordinal ? lanes_[strategy]->extra+ordinal-1 : strategy;
}

std::optional<U> Group::find_order(Word id) const {
  if (!on_owner()) return {};
  const auto lane=orders_.find({id});
  if (!lane || !lanes_[*lane]->intent.intent_id) return {};
  return *lane;
}

std::optional<U> Group::account_reserved(Word account) const {
  if (!on_owner()) return {};
  auto i=accounts_.find({account});
  if (!i) return {};
  return reserved_[*i];
}

std::optional<std::int64_t> Group::position(Word account,Word venue,Word instrument) const {
  if (!on_owner()) return {};
  auto i=instruments_.find({account,venue,instrument});
  if (!i) return {};
  return positions_[*i];
}

std::optional<BusinessBalanceV1> Group::balance(Word lane) const {
  if (!on_owner() || lane>=lanes_.size()) return {};
  const auto& l=*lanes_[lane];
  const auto& s=l.cfg.scope;
  auto result=l.view;
  result.revoked=lanes_[l.root]->view.revoked;
  const auto held=l.oms.reserved_lots({s.tenant_id,s.account_id,s.instrument_id});
  const auto position=l.oms.position_lots(s.tenant_id,s.account_id,s.instrument_id);
  if (!held || (!position && result.internal+result.external)) return {};
  result.reserved=*held;
  result.position=position.value_or(0);
  return result;
}

Step Group::quote(Word i,const Quote& q,Word evaluated,Word now,const Evidence* proof) {
  if (!on_owner() || i>=strategies_) return Step::Refused;
  if (isolated_) return Step::Isolated;
  const auto& root=*lanes_[i];
  const auto& cfg=root.cfg;
  if (q.source!=cfg.strategy.source || q.venue!=cfg.strategy.venue ||
      q.instrument!=cfg.strategy.instrument || stopped_ || !now) return Step::Refused;
  if (now<now_) return Step::Refused;
  now_=now;
  if (bool(proof)!=bool(cfg.promotion &&
      runtime::plugin_rollout_selects_v1(cfg.promotion->manifest,q.sequence))) return Step::Refused;
  Event e{Op::Quote,root.opened ? root.extra+root.opened-1 : i,now};
  e.book=q;
  e.evaluated=evaluated;
  if (proof) {
    const auto& v=proof->approved_evaluation();
    if (!cfg.promotion || v.approval!=*cfg.promotion || v.source_sequence!=q.sequence ||
        !proof->matches(q,cfg.strategy,evaluated)) return Step::Refused;
    e.generation=v.approval.manifest.generation;
    e.signal=proof->signal_value();
  }
  const auto prior=quotes_.find({q.source.feed,q.source.partition,q.source.epoch,q.sequence});
  if (prior && Event::decode(history_->rows[*prior].input).book!=q) {
    isolated_=true;
    return Step::Isolated;
  }
  if (prior && q.sequence<=root.evaluator.seen_count()) return Step::Replay;
  if (root.opened>=(cfg.order_capacity ? cfg.order_capacity : cfg.strategy.max_sequence))
    return Step::Refused;
  return turn(e);
}

Step Group::confirm(Word buy,Word sell,const InternalPairV1& pair,Word now) {
  Event e{Op::Pair,buy,now,sell};
  e.pair=pair;
  return turn(e);
}

Step Group::submit(Word lane,Word now,Fact& output) {
  return turn({Op::Submit,lane,now},&output);
}
Step Group::cancel(Word lane,Word request,Word now,Fact& output) {
  return turn({Op::Cancel,lane,now,0,request},&output);
}
Step Group::report(Word lane,const MemoryScopeV1& s,const Fact& f,Word now) {
  if (!on_owner() || lane>=lanes_.size()) return Step::Refused;
  if (lanes_[lane]->cfg.scope!=s) return Step::Refused;
  Event e{Op::Report,lane,now};
  e.fact=f;
  return turn(e);
}
Step Group::correct(Word lane,const Correction& c,Word now) {
  Event e{Op::Correction,lane,now};
  e.correction=c;
  return turn(e);
}
Step Group::withdraw(Word lane,Word now) { return turn({Op::Withdraw,lane,now}); }
Step Group::revoke(Word lane,Word now) { return turn({Op::Revoke,lane,now}); }
Step Group::close_day(Word day,Word now) { return turn({Op::Close,0,now,0,day}); }

Step Group::turn(const Event& e,Fact* output) {
  if (output) *output={};
  if (!on_owner() || stopped_ || e.lane>=lanes_.size() || !e.now || e.now<now_) return Step::Refused;
  runtime::HotPathIoScopeV1 hot;
  now_=e.now;
  if (history_->rows.size()>=history_->rows.capacity()) {
    isolated_=true;
    return Step::Isolated;
  }
  Fact request{};
  const auto result=transition(e,request);
  if (result==Step::Refused || result==Step::Replay) return result;
  if (result==Step::Isolated || !publish(e,result,request)) {
    isolated_=true;
    return Step::Isolated;
  }
  if (output) *output=request;
  return result;
}

bool Group::publish(const Event& e,Step result,const Fact& request) {
  Result r{U(result)};
  auto at=r.begin()+1;
  const auto record=[&](U i) {
    auto b=balance(i);
    if (!b) return false;
    const auto filled=b->internal+b->external;
    auto& l=*lanes_[i];
    reserved_[l.account]=reserved_[l.account]-l.prior_reserved+b->reserved;
    positions_[l.instrument]+=b->position-l.prior_position;
    l.prior_reserved=b->reserved;
    l.prior_position=b->position;
    if (filled+b->reserved+b->withdrawn!=l.intent.open_quantity_lots ||
        b->position!=(l.cfg.strategy.side==Side::Buy ? std::int64_t(filled) : -std::int64_t(filled)))
      return false;
    for (U w:std::array<U,11>{b->internal,b->external,b->reserved,b->notional_ticks,
           b->cancel_id,U(b->position),b->sent,b->accepted,b->cancelled,b->rejected,b->revoked})
      *at++=w;
    return true;
  };
  if (!record(e.lane) || (e.op==Op::Pair && !record(e.peer))) return false;
  if (result==Step::Withdrawn) *at++=lanes_[e.lane]->view.withdrawn;
  const auto words=memory_route_words_v1(request);
  std::copy(words.begin(),words.end(),at);
  const auto& s=history_->config.group;
  const U n=header_rows_+history_->rows.size()+1;
  const auto input=e.encode();
  history_->rows.push_back({input,r});
  return writer_->recorder.record({n,s.tenant,s.partition,s.generation,n,e.lane+1,U(e.op),1},
      e.now,e.now,input,r);
}

Step Group::transition(const Event& e,Fact& out) {
  auto& l=*lanes_[e.lane];
  auto& b=l.view;
  const auto& c=l.cfg;
  const auto& s=c.scope;
  auto& root=*lanes_[l.root];
  if (e.op==Op::Revoke) {
    if (e.lane!=l.root) return Step::Refused;
    if (b.revoked) return Step::Replay;
    b.revoked=true;
    return Step::Revoked;
  }
  if (e.op==Op::Close) {
    if (closed_ || e.id<=day_ || e.id>UINT32_MAX ||
        !contracts::TradingDayV1{c.reference.calendar.id,c.reference.calendar.revision,
                                 std::uint32_t(e.id)}.valid()) return Step::Refused;
    closed_=true;
    day_=e.id;
    return Step::DayClosed;
  }
  if (e.op==Op::Report) return receive(e);
  if (e.op==Op::Correction) return revise(e);
  if (e.op==Op::Withdraw) {
    if (b.withdrawn) return Step::Replay;
    if (isolated_ || recovered_ || b.sent || !l.intent.intent_id ||
        b.internal>=c.strategy.lots) return Step::Refused;
    const auto remaining=c.strategy.lots-b.internal;
    if (!l.oms.withdraw_unsent(s.tenant_id,c.reservation,remaining)) return Step::Isolated;
    b.withdrawn=remaining;
    return Step::Withdrawn;
  }
  if (e.op==Op::Cancel) {
    if (reports_only_ || !b.sent || !e.id || e.id==c.plan || b.rejected || b.cancelled ||
        b.external==l.plan.lots) return Step::Refused;
    if (b.cancel_id) return b.cancel_id==e.id ? Step::Replay : Step::Refused;
    if (cancel_ids_.find({e.id})) return Step::Refused;
    if (l.oms.begin_external_cancel(s.tenant_id,c.reservation,e.id)!=CancelRequestStatusV1::Accepted ||
        !cancel_ids_.insert({e.id},e.lane)) return Step::Isolated;
    b.cancel_id=e.id;
    out={0,Kind::CancelRequest,l.plan,l.quote,0,e.id,0,e.id,0,0};
    return Step::CancelRequested;
  }
  if (isolated_ || closed_ || root.view.revoked || b.withdrawn) return Step::Refused;
  if (recovered_) return e.op==Op::Submit && b.sent ? Step::Replay : Step::Refused;
  if (e.op==Op::Pair) return match(e);
  if (e.op==Op::Submit) {
    if (b.sent) return Step::Replay;
    if (reserved_[l.account]>c.limit || !l.intent.intent_id || b.internal>=c.strategy.lots || !l.expiry.fresh(e.now,0))
      return Step::Refused;
    l.plan.lots=c.strategy.lots-b.internal;
    b.sent=true;
    out={0,Kind::Submit,l.plan,l.quote,0,c.plan,0,0,l.plan.lots,0};
    return Step::Submitted;
  }
  if (e.op!=Op::Quote || l.intent.intent_id || e.book.trading_day.yyyymmdd!=day_) return Step::Refused;
  const auto& q=e.book;
  const MemoryDispatchTimeV1 expiry{q.exchange_time_ns,q.receive_time_ns,e.evaluated,c.strategy.max_age_ns};
  if (!expiry.fresh(e.now,0)) return Step::Refused;
  const bool selected=c.promotion && runtime::plugin_rollout_selects_v1(c.promotion->manifest,q.sequence);
  // Non-selected observations advance continuity but cannot route.
  if ((selected && e.generation!=c.promotion->manifest.generation) ||
      (!selected && e.generation)) return Step::Refused;
  if (e.lane!=(root.opened ? root.extra+root.opened-1 : l.root)) return Step::Refused;
  const runtime::FixedIndexV1<4>::Key key{q.source.feed,q.source.partition,q.source.epoch,q.sequence};
  if (const auto prior=quotes_.find(key)) {
    if (Event::decode(history_->rows[*prior].input).book!=q) return Step::Isolated;
  } else if (!quotes_.insert(key,history_->rows.size())) return Step::Isolated;
  auto decision=root.evaluator.evaluate(q,e.evaluated);
  using Q=strategy_sim::QuoteDecisionStatusV1;
  if (decision.status==Q::ReplayCandidate || decision.status==Q::ReplayNoSignal) return Step::Replay;
  if (decision.status!=Q::Candidate && decision.status!=Q::NoSignal) return Step::Isolated;
  if (c.promotion) {
    if (!selected) return Step::Observed;
    decision=strategy_sim::derive_promoted_quote_decision_v1(c.strategy,q,decision,e.signal);
  }
  if (decision.status==Q::NoSignal) return Step::Observed;
  if (!decision.intent) return Step::Isolated;
  const U held=reserved_[l.account];
  if (held>c.limit || c.strategy.lots>c.limit-held) return Step::Observed;
  const auto prepared=l.oms.prepare({c.plan,c.reservation,*decision.intent,c.order,c.revision,c.reservation});
  if (prepared.status()==RiskOmsStatusV1::LimitExceeded) return Step::Observed;
  if (prepared.status()!=RiskOmsStatusV1::Ready || !prepared.prospective_token() ||
      l.oms.apply(prepared).status!=RiskOmsStatusV1::Applied) return Step::Isolated;
  ++root.opened;
  l.intent=*decision.intent;
  l.intent.risk_admission_token=*prepared.prospective_token();
  l.expiry=expiry;
  l.quote=q.sequence;
  l.plan={c.plan,l.intent.intent_id,s.tenant_id,s.account_id,c.order,c.revision,c.reservation,
      s.venue_id,s.instrument_id,c.strategy.lots,l.intent.risk_admission_token,c.strategy.side,
      c.strategy.threshold_ticks,s.venue_session_id};
  return Step::Reserved;
}
} // namespace gtrader::execution_projection

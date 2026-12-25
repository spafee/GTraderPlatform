#include "memory_business_internal.hpp"
#include <gtrader/execution/trade_report_message_v1.hpp>
#include <gtrader/strategy_sim/quote_message_v1.hpp>
#include <gtrader/gateway_sim/simulated_fill_v1.hpp>

namespace gtrader::execution_projection {
using namespace business;
using namespace trading_sim;
using Group=MemoryBusinessGroupV1;
using Step=BusinessStepV1;
using Kind=MemoryRouteKindV1;
using Side=contracts::Side;

namespace {
bool fits(U total,U lots,U ticks) noexcept {
  return ticks && lots<=(UINT64_MAX-total)/ticks;
}
}

Step Group::ingest(Word lane,const MemoryScopeV1& scope,const runtime::RuntimeMessageViewV1& frame,
                   Word now,const Evidence* proof) {
  if (!on_owner() || lane>=lanes_.size() || lanes_[lane]->cfg.scope!=scope) return Step::Refused;
  if (frame.kind==strategy_sim::kQuoteMessageKindV1) {
    const auto q=strategy_sim::decode_quote_message_v1(frame);
    return q ? quote(lane,q->quote,q->evaluation_time_ns,now,proof) : Step::Refused;
  }
  const auto decoded=execution::decode_trade_report_message_v1(frame);
  const auto& l=*lanes_[lane];
  if (!decoded || proof || !l.view.sent || decoded->source_epoch!=scope.epoch) return Step::Refused;
  const auto& r=decoded->report;
  const auto& h=r.envelope;
  const auto& p=l.plan;
  if (h.tenant_id!=scope.tenant_id || h.partition_key!=scope.partition_key ||
      h.producer_id!=scope.producer_id || h.correlation_id!=p.plan_id || h.causation_id!=p.plan_id ||
      r.order_id!=p.order_id || r.order_revision!=p.order_revision || r.account_id!=p.account_id ||
      r.venue_session_id!=scope.venue_session_id || r.venue_id!=p.venue_id ||
      r.instrument_id!=p.instrument_id || r.side!=p.side) return Step::Refused;
  return report(lane,scope,{0,Kind::Fill,p,l.quote,h.producer_sequence,h.event_id,
      r.execution_id,0,r.quantity_lots,r.price_ticks},now);
}

Step Group::match(const Event& e) {
  const auto& p=e.pair;
  const auto& c=history_->config;
  if (!p.sequence || e.peer>=lanes_.size() || e.peer==e.lane ||
      !p.producer || p.producer!=c.internal_producer || !p.epoch ||
      p.epoch!=c.internal_epoch || !c.internal_session) return Step::Refused;
  if (p.sequence<=pair_sequence_) {
    const auto previous=Event::decode(history_->rows[pairs_[p.sequence-1]].input);
    return previous.pair==p && previous.lane==e.lane && previous.peer==e.peer ?
           Step::Replay : Step::Isolated;
  }
  auto& buy=*lanes_[e.lane];
  auto& sell=*lanes_[e.peer];
  if (p.sequence!=pair_sequence_+1 || pair_sequence_>=pairs_.size() ||
      buy.view.sent || sell.view.sent || buy.view.internal || sell.view.internal ||
      sell.view.withdrawn || lanes_[sell.root]->view.revoked || reserved_[buy.account]>buy.cfg.limit ||
      reserved_[sell.account]>sell.cfg.limit || buy.plan.side!=Side::Buy || sell.plan.side!=Side::Sell ||
      !active_slot(e.lane) || !active_slot(e.peer) ||
      !work_[buy.slot].expiry.fresh(e.now,0) || !work_[sell.slot].expiry.fresh(e.now,0)) return Step::Refused;
  const auto proposal=crossing::propose(work_[buy.slot].intent,work_[sell.slot].intent,c.policy,c.price,
      {p.buy.event,c.group.tenant,buy.plan.instrument_id,p.producer,p.sequence,
       buy.plan.plan_id,sell.plan.plan_id,1}).proposal;
  if (!proposal || proposal->price_snapshot_id!=p.snapshot || p.policy!=proposal->policy_version ||
      p.price!=proposal->reference_price_ticks || !p.lots || p.lots>proposal->quantity_lots ||
      !fits(0,p.lots,p.price) || p.buy.execution==p.sell.execution || p.buy.event==p.sell.event)
    return Step::Refused;
  const auto prepare=[&](Partition& l,const InternalFillV1& f)->std::optional<PreparedTradeV1> {
    auto plan=l.plan;
    if (f.order!=plan.order_id || f.reservation!=plan.reservation_id || f.intent!=plan.intent_id ||
        f.token!=plan.risk_token || !f.execution || !f.event || pair_events_.find({f.event}) ||
        pair_executions_.find({f.execution})) return {};
    plan.expected_venue_session_id=c.internal_session;
    const auto trade=gateway_sim::simulated_fill_v1(plan,
        {plan.tenant_id,p.producer,plan.instrument_id,p.epoch},p.sequence,f.event,
        f.execution,c.internal_session,p.lots,p.price);
    if (!trade) return {};
    auto prepared=l.oms.prepare_trade({*trade,plan.plan_id,c.internal_session,
        plan.risk_token,plan.reservation_id,{plan.tenant_id,p.producer,plan.instrument_id,p.epoch,f.event}});
    if (prepared.status()!=TradeApplyStatusV1::Ready) return {};
    return prepared;
  };
  const auto a=prepare(buy,p.buy),b=prepare(sell,p.sell);
  if (!a || !b) return Step::Refused;
  // Distinct, private books. Both preflights precede either mutation and
  // only one record publishes the two outcomes to the group consumer.
  if (buy.oms.apply_trade(*a)!=TradeApplyStatusV1::Applied ||
      sell.oms.apply_trade(*b)!=TradeApplyStatusV1::Applied) return Step::Isolated;
  for (const auto& f:{p.buy,p.sell})
    if (!pair_events_.insert({f.event},pair_sequence_) ||
        !pair_executions_.insert({f.execution},pair_sequence_)) return Step::Isolated;
  pairs_[pair_sequence_++]=history_->rows.size();
  buy.view.internal=sell.view.internal=p.lots;
  buy.view.notional_ticks=sell.view.notional_ticks=p.lots*U(p.price);
  return Step::Matched;
}

Step Group::receive(const Event& e) {
  auto& l=*lanes_[e.lane];
  auto& b=l.view;
  const auto& p=l.plan;
  const auto& f=e.fact;
  const auto& s=l.cfg.scope;
  if (!b.sent || f.plan!=p || l.quote!=f.quote_sequence || f.source_sequence<2 ||
      !valid_memory_route_fact_v1(f,s,0,f.source_sequence)) return Step::Isolated;
  const U src=l.reports_source,n=l.reports;
  if (auto prior=source_sequences_.find({src,f.source_sequence})) {
    const auto old=Event::decode(history_->rows[*prior].input);
    return old.lane==e.lane && old.fact==f ? Step::Replay : Step::Isolated;
  }
  if (f.source_sequence!=source_next_[src] || n>=l.report_capacity || b.rejected ||
      (b.cancelled && f.kind!=Kind::Fill) || source_events_.find({src,f.event_id})) return Step::Isolated;
  const auto session=s.venue_session_id;
  switch (f.kind) {
    case Kind::Accepted:
      if (b.accepted || b.external==p.lots) return Step::Isolated;
      b.accepted=true;
      break;
    case Kind::Rejected:
      // Negative reports never grant reusable funds without reconciliation.
      if (b.accepted || l.had_fill) return Step::Isolated;
      b.rejected=true;
      break;
    case Kind::Cancelled: {
      if (!b.cancel_id || b.cancel_id!=f.cancel_request_id || f.lots!=p.lots-b.external ||
          acknowledgements_.find({s.venue_id,session,f.event_id})) return Step::Isolated;
      const contracts::ExternalCancelConfirmedV1 cancel{
          {f.event_id,s.tenant_id,s.partition_key,s.producer_id,f.source_sequence,
           p.plan_id,b.cancel_id,1},s.venue_id,session,f.event_id,b.cancel_id,s.account_id,
          p.order_id,p.order_revision,p.reservation_id,s.instrument_id,p.side,f.lots};
      if (l.oms.apply_external_cancel(cancel)!=CancelApplyStatusV1::Applied ||
          !acknowledgements_.insert({s.venue_id,session,f.event_id},e.lane)) return Step::Isolated;
      b.cancelled=true;
      break;
    }
    case Kind::Fill: {
      if (f.lots>p.lots-b.external || !fits(b.notional_ticks,f.lots,f.price_ticks) ||
          executions_.find({s.venue_id,session,f.execution_id})) return Step::Isolated;
      const auto trade=gateway_sim::simulated_fill_v1(p,
          {s.tenant_id,s.producer_id,s.partition_key,s.epoch},f.source_sequence,
          f.event_id,f.execution_id,session,f.lots,f.price_ticks);
      if (!trade) return Step::Isolated;
      const auto prepared=l.oms.prepare_trade({*trade,p.plan_id,session,p.risk_token,p.reservation_id,
          {s.tenant_id,s.producer_id,s.partition_key,s.epoch,f.event_id}});
      if (l.oms.apply_trade(prepared)!=TradeApplyStatusV1::Applied ||
          fills_.size()==fills_.capacity() ||
          !executions_.insert({s.venue_id,session,f.execution_id},fills_.size())) return Step::Isolated;
      fills_.push_back({e.lane,f.lots,U(f.price_ticks)});
      l.had_fill=true;
      b.external+=f.lots;
      b.notional_ticks+=f.lots*U(f.price_ticks);
      break;
    }
    default: return Step::Isolated;
  }
  if (!source_events_.insert({src,f.event_id},n) ||
      !source_sequences_.insert({src,f.source_sequence},history_->rows.size())) return Step::Isolated;
  ++source_next_[src];
  ++l.reports;
  return Step::Reported;
}

Step Group::revise(const Event& e) {
  auto& l=*lanes_[e.lane];
  const auto& c=e.correction;
  const auto& s=l.cfg.scope;
  if (!execution::ExecutionCorrectionLedgerV2::valid_event(c) ||
      c.producer_id!=l.cfg.correction_producer || c.source_epoch!=l.cfg.correction_epoch ||
      c.source_key.partition_key!=s.partition_key || c.target.venue_session_id!=s.venue_session_id)
    return Step::Isolated;
  const U src=l.corrections_source;
  if (auto prior=source_sequences_.find({src,c.producer_sequence})) {
    const auto old=Event::decode(history_->rows[*prior].input);
    return old.lane==e.lane && old.correction.tie()==c.tie() ? Step::Replay : Step::Isolated;
  }
  const auto which=executions_.find({s.venue_id,s.venue_session_id,c.target.execution_id});
  const runtime::FixedIndexV1<3>::Key key{s.venue_id,s.venue_session_id,c.correction_id};
  if (!which || fills_[*which].lane!=e.lane || c.producer_sequence!=source_next_[src] ||
      l.corrections>=l.cfg.correction_capacity || corrections_.find(key) ||
      source_events_.find({src,c.source_event_id})) return Step::Isolated;
  auto& b=l.view;
  auto& fill=fills_[*which];
  const auto other=b.notional_ticks-fill.lots*fill.price;
  const U qty=c.replacement ? c.replacement->quantity_lots : 0;
  const U price=c.replacement ? U(c.replacement->price_ticks) : 0;
  if (qty>l.plan.lots-(b.external-fill.lots) || (qty && !fits(other,qty,price))) return Step::Isolated;
  const auto prepared=l.oms.prepare_revision(c,l.plan.risk_token,true);
  if (l.oms.apply_correction(prepared)!=CorrectionApplyStatusV1::Applied ||
      !corrections_.insert(key,e.lane) || !source_events_.insert({src,c.source_event_id},e.lane) ||
      !source_sequences_.insert({src,c.producer_sequence},history_->rows.size())) return Step::Isolated;
  ++source_next_[src];
  ++l.corrections;
  b.external=b.external-fill.lots+qty;
  b.notional_ticks=other+qty*price;
  fill={e.lane,qty,price};
  return Step::Corrected;
}
} // namespace gtrader::execution_projection

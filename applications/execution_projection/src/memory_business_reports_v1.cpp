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

// Changes are independent of the immutable submit and do not free cash.
// Only the reply switches terms. Reports between the request and reply
// are still checked against the preceding version.
Step Group::amend(const Event& e,const AmendCapture* capture) {
  if (amendments_.empty() || e.id || !e.amendment.request) return Step::Refused;
  const auto& l=*lanes_[e.lane];
  const auto& b=l.view;
  const auto& a=e.amendment;
  auto& state=amendments_[e.lane];
  const bool request=e.op==Op::Amend;
  auto& rows=request ? amendment_requests_ : amendment_answers_;
  if (const auto prior=rows.find({a.request})) {
    const auto old=Event::decode(history_->rows[*prior].input);
    if (old.op==e.op && old.lane==e.lane && old.amendment==a &&
        (request || old.peer==e.peer)) return Step::Replay;
    return request ? Step::Refused : Step::Isolated;
  }
  const auto& current=state.effective;
  const auto total=current.request ? current.lots : l.plan.lots;
  const auto limit=current.request ? current.limit_ticks : l.plan.limit_price_ticks;
  if (request) {
    if (isolated_ || closed_ || recovered_ || reports_only_ || lanes_[l.root]->view.revoked ||
        rows.size()==rows.capacity() || cancel_ids_.find({a.request}) || !active_slot(e.lane) ||
        !b.sent || !b.accepted || b.cancel_id || b.rejected || b.cancelled || state.pending.request ||
        a.revision!=current.revision+1 || a.revision==UINT64_MAX || b.external!=e.peer ||
        l.amended_full || b.external>=total || b.external>=a.lots || a.lots>l.plan.lots ||
        (a.lots==total && a.limit_ticks==limit) ||
        !contracts::within_positive_limit_v1(l.plan.side,l.plan.limit_price_ticks,a.limit_ticks))
      return Step::Refused;
    // The request does not change cash or positions. Bind its counter evidence
    // to this turn's next ordinal before consuming the ID or blocking cancels.
    if (capture && !(*capture)(writer_->pins.size()+history_->rows.size()+1)) return Step::Refused;
    if (!rows.insert({a.request},history_->rows.size())) return Step::Isolated;
    state.pending=a;
    return Step::AmendRequested;
  }
  const bool accepted=e.op==Op::AmendAccepted;
  if (a!=state.pending || e.peer!=b.external || b.cancel_id || b.rejected || b.cancelled ||
      (accepted && (!active_slot(e.lane) || l.amended_full ||
                    b.external>=a.lots || b.external>=total)) ||
      !rows.insert({a.request},history_->rows.size())) return Step::Isolated;
  state.pending={};
  if (!accepted) return Step::AmendRejected;
  state.effective=a;
  return Step::AmendAccepted;
}

Step Group::receive(const Event& e) {
  auto& l=*lanes_[e.lane];
  auto& b=l.view;
  const auto& p=l.plan;
  const auto& f=e.fact;
  const auto& s=l.cfg.scope;
  if (!b.sent || f.plan!=p || l.quote!=f.quote_sequence || f.source_sequence<2 ||
      !valid_memory_route_fact_v1(f,s,0,f.source_sequence)) return Step::Isolated;
  auto& source=sources_[l.reports_source];
  const U n=l.reports;
  if (auto prior=source.prior(f.source_sequence)) {
    const auto old=Event::decode(history_->rows[*prior].input);
    return old.lane==e.lane && old.fact==f ? Step::Replay : Step::Isolated;
  }
  if (l.cancel_final || f.source_sequence!=source.next() || n>=l.report_capacity || b.rejected ||
      (b.cancelled && f.kind!=Kind::Fill) || source.events.find({f.event_id})) return Step::Isolated;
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
      auto limit=p.limit_price_ticks;
      if (!amendments_.empty()) {
        const auto& active=amendments_[e.lane].effective;
        if (active.request) {
          limit=active.limit_ticks;
          if (l.amended_full || b.external>=active.lots || f.lots>active.lots-b.external ||
              !contracts::within_positive_limit_v1(p.side,limit,f.price_ticks)) return Step::Isolated;
        }
      }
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
      if (!amendments_.empty()) fill_limits_.push_back(limit);
      l.had_fill=true;
      b.external+=f.lots;
      if (!amendments_.empty() && b.external==amendments_[e.lane].effective.lots)
        l.amended_full=true;
      b.notional_ticks+=f.lots*U(f.price_ticks);
      break;
    }
    default: return Step::Isolated;
  }
  if (!source.append(f.event_id,history_->rows.size())) return Step::Isolated;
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
  auto& source=sources_[l.corrections_source];
  if (auto prior=source.prior(c.producer_sequence)) {
    const auto old=Event::decode(history_->rows[*prior].input);
    return old.lane==e.lane && old.correction.tie()==c.tie() ? Step::Replay : Step::Isolated;
  }
  const auto which=executions_.find({s.venue_id,s.venue_session_id,c.target.execution_id});
  const runtime::FixedIndexV1<3>::Key key{s.venue_id,s.venue_session_id,c.correction_id};
  if (!which || fills_[*which].lane!=e.lane || c.producer_sequence!=source.next() ||
      l.corrections>=l.cfg.correction_capacity || corrections_.find(key) ||
      source.events.find({c.source_event_id})) return Step::Isolated;
  auto& b=l.view;
  auto& fill=fills_[*which];
  const auto other=b.notional_ticks-fill.lots*fill.price;
  const U qty=c.replacement ? c.replacement->quantity_lots : 0;
  const U price=c.replacement ? U(c.replacement->price_ticks) : 0;
  if (qty>l.plan.lots-(b.external-fill.lots) || (qty && !fits(other,qty,price))) return Step::Isolated;
  if (!amendments_.empty()) {
    const auto& active=amendments_[e.lane].effective;
    if ((active.request && b.external-fill.lots+qty>active.lots) ||
        (qty && !contracts::within_positive_limit_v1(l.plan.side,fill_limits_[*which],
                                                     c.replacement->price_ticks)))
      return Step::Isolated;
  }
  const auto prepared=l.oms.prepare_revision(c,l.plan.risk_token,true);
  if (l.oms.apply_correction(prepared)!=CorrectionApplyStatusV1::Applied ||
      !corrections_.insert(key,e.lane) ||
      !source.append(c.source_event_id,history_->rows.size())) return Step::Isolated;
  ++l.corrections;
  b.external=b.external-fill.lots+qty;
  // A subsequent correction can restore risk, never a completed native order.
  if (!amendments_.empty() && amendments_[e.lane].effective.request &&
      b.external==amendments_[e.lane].effective.lots) l.amended_full=true;
  b.notional_ticks=other+qty*price;
  fill={e.lane,qty,price};
  return Step::Corrected;
}
} // namespace gtrader::execution_projection

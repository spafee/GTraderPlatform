#include <gtrader/execution_projection/memory_settlement_delivery_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

namespace gtrader::execution_projection {
using Delivery=MemorySettlementDeliveryV1;

// Ordered logical words, never raw object memory. Device/inode and the
// process-local receiver handle are provenance, not economic identities.
Delivery::MemorySettlementDeliveryV1(const Replay::JointHandoff& h)
    : candidate_(std::make_shared<Receipt>()),version_(h.projection_version) {
  candidate_->key={h.consumer,h.origin.cut.scope,h.origin.cut.attempted};
  const auto put=[&](auto... fields) {
    (candidate_->committed.push_back(static_cast<Word>(fields)),...);
  };
  const auto& s=key().scope;
  const auto& m=h.origin.manifest;
  put(1,h.consumer,s.tenant,s.partition,s.generation,s.revision,key().ordinal,
      m.domain,m.schema,m.code,m.configuration,m.initial,m.references,m.seed,m.experiment,
      h.origin.file.length,h.origin.file.crc32,h.projection_version,h.generation,
      h.trading_day,h.external_facts,h.accounts.size());
  for (const auto& a:h.accounts) {
    const auto& f=a.terms;
    funding_.push_back(f);
    const auto& c=f.currency;
    put(f.account,c.id,c.revision,c.minor_units,c.code.size());
    for (unsigned char ch:c.code) put(ch);
    const auto& b=a.cash;
    put(f.opening_balance,f.margin_per_lot,f.fee_per_lot,a.available_lots,b.archive_ordinal,
        b.filled_lots,b.working_lots,b.balance,b.available,b.used_margin,b.frozen_margin,
        b.commission,b.frozen_commission);
  }
  put(h.positions.size());
  for (const auto& p:h.positions) put(p.account,p.venue,p.instrument,p.lots);
  put(h.orders.size());
  for (const auto& o:h.orders) {
    const auto& b=o.balance;
    put(o.account,o.venue,o.instrument,o.order,o.reservation,o.intent,b.internal,b.external,
        b.reserved,b.notional_ticks,b.cancel_id,b.position,b.sent,b.accepted,b.cancelled,
        b.rejected,b.revoked,b.withdrawn);
  }
  put(h.receivers.size());
  for (const auto& r:h.receivers) {
    const auto& f=r.scope;
    put(f.tenant_id,f.account_id,f.venue_id,f.instrument_id,f.venue_session_id,
        f.producer_id,f.partition_key,f.epoch,f.trading_day,f.book_id,f.feed_id,
        f.feed_partition,f.feed_epoch,r.term,r.last_quote,r.quote_barrier,r.receiver_ns,
        r.orders,r.facts,r.position,r.reserved,r.isolated);
  }
  put(h.lines.size());
  for (const auto& line:h.lines) {
    const auto& t=line.original;
    const auto& e=t.envelope;
    put(e.event_id,e.tenant_id,e.partition_key,e.producer_id,e.producer_sequence,
        e.correlation_id,e.causation_id,e.schema_version,t.execution_id,t.order_id,
        t.order_revision,t.account_id,t.venue_session_id,t.venue_id,t.instrument_id,t.side,
        t.quantity_lots,t.price_ticks,line.source_epoch,line.effective_lots,
        line.effective_price_ticks.has_value(),line.effective_price_ticks.value_or(0),
        line.correction.has_value());
    if (line.correction) {
      const auto& c=*line.correction;
      const auto& a=c.source_key;
      const auto& b=c.target_source_key;
      put(c.source_event_id,c.tenant_id,c.venue_id,c.producer_id,c.source_epoch,
          c.producer_sequence,c.correction_id,c.target_source_event_id,c.target.tenant_id,
          c.target.venue_id,c.target.venue_session_id,c.target.execution_id,
          c.predecessor_revision,c.revision,c.kind,a.tenant_id,a.producer_id,a.partition_key,
          a.epoch,a.event_id,b.tenant_id,b.producer_id,b.partition_key,b.epoch,b.event_id,
          c.replacement.has_value());
      if (c.replacement) {
        const auto& r=*c.replacement;
        put(r.account_id,r.instrument_id,r.side,r.order_id,r.order_revision,r.quantity_lots,r.price_ticks);
      }
    }
  }
}

std::unique_ptr<Delivery> Delivery::prepare(const Replay& replay,Word consumer,Word version,
    const std::filesystem::path& local,const Replay::Reconciliation& proof,
    std::span<FencedCounterV1* const> receivers) try {
  auto h=replay.handoff(consumer,version,local,proof,receivers);
  if (!h) return {};
  auto delivery=std::unique_ptr<Delivery>(new Delivery(*h));
  delivery->prefix_=replay.verified_prefix();
  return delivery;
} catch (const std::bad_alloc&) { return {}; }

std::unique_ptr<Delivery> Delivery::prepare_next(
    const Replay& replay,const std::filesystem::path& local,const Replay::Reconciliation& proof,
    std::span<FencedCounterV1* const> receivers) const {
  if (runtime::HotPathIoScopeV1::active() || status_!=Status::Confirmed || !replay.extends(prefix_) ||
      proof.origin.cut.scope!=key().scope || proof.origin.cut.attempted<=key().ordinal ||
      proof.accounts.size()!=funding_.size()) return {};
  // Terms stay fixed across a cumulative projection. A new tariff needs
  // an explicit rebase, not a silent rewrite of the prior balances.
  for (std::size_t i=0;i<funding_.size();++i) {
    const auto& a=funding_[i];
    const auto& b=proof.accounts[i].terms;
    if (a.group!=b.group || a.account!=b.account || a.currency!=b.currency ||
        a.opening_balance!=b.opening_balance || a.margin_per_lot!=b.margin_per_lot ||
        a.fee_per_lot!=b.fee_per_lot) return {};
  }
  auto next=prepare(replay,key().consumer,version_,local,proof,receivers);
  if (next) next->prior_=candidate_;
  return next;
}

Delivery::Status Delivery::submit_once(Consumer& sink) noexcept {
  if (runtime::HotPathIoScopeV1::active() || busy_) return Status::Forbidden;
  if (status_!=Status::Ready) return status_;
  status_=Status::Unknown;
  busy_=true;
  try {
    const auto attempt=sink.submit(*candidate_,prior_.get());
    if (attempt==Attempt::Rejected) status_=Status::Rejected;
    if (attempt==Attempt::Conflict) status_=Status::Conflict;
  } catch (...) { /* Ambiguous delivery. Only an independent lookup can resolve it. */ }
  busy_=false;
  return status_;
}

Delivery::Status Delivery::resolve(Consumer& sink) noexcept {
  if (runtime::HotPathIoScopeV1::active() || busy_) return Status::Forbidden;
  if (status_!=Status::Ready && status_!=Status::Unknown) return status_;
  status_=Status::Unknown;
  busy_=true;
  try {
    if (const auto receipt=sink.lookup(key()))
      status_=receipt->key==key() && receipt->committed==candidate_->committed ?
          Status::Confirmed : Status::Conflict;
  } catch (...) { /* Leave unresolved. */ }
  busy_=false;
  return status_;
}
}

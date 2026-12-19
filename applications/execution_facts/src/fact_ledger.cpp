#include <gtrader/execution/fact_ledger.hpp>

namespace gtrader::execution {

ExecutionFactLedger::EventKey ExecutionFactLedger::event_key(
    const runtime::EventEnvelopeV1& envelope) noexcept {
  return {envelope.tenant_id, envelope.producer_id, envelope.partition_key,
          envelope.event_id};
}

ExecutionFactLedger::StreamKey ExecutionFactLedger::stream_key(
    const runtime::EventEnvelopeV1& envelope) noexcept {
  return {envelope.tenant_id, envelope.producer_id, envelope.partition_key};
}

ExecutionFactLedger::ExecutionKey ExecutionFactLedger::execution_key(
    const TradeReportV1& report) noexcept {
  return {report.envelope.tenant_id, report.venue_id, report.venue_session_id,
          report.execution_id};
}

bool ExecutionFactLedger::valid(const TradeReportV1& report) noexcept {
  return report.envelope.valid() && report.execution_id != 0 &&
         report.order_id != 0 && report.order_revision != 0 &&
         report.account_id != 0 && report.venue_session_id != 0 &&
         report.venue_id != 0 && report.instrument_id != 0 &&
         (report.side == contracts::Side::Buy ||
          report.side == contracts::Side::Sell) &&
         report.quantity_lots != 0 && report.price_ticks > 0;
}

bool ExecutionFactLedger::identical(const TradeReportV1& left,
                                    const TradeReportV1& right) noexcept {
  const auto& a = left.envelope;
  const auto& b = right.envelope;
  return a.event_id == b.event_id && a.tenant_id == b.tenant_id &&
         a.partition_key == b.partition_key && a.producer_id == b.producer_id &&
         a.producer_sequence == b.producer_sequence &&
         a.correlation_id == b.correlation_id &&
         a.causation_id == b.causation_id &&
         a.schema_version == b.schema_version &&
         left.execution_id == right.execution_id &&
         left.order_id == right.order_id &&
         left.order_revision == right.order_revision &&
         left.account_id == right.account_id &&
         left.venue_session_id == right.venue_session_id &&
         left.venue_id == right.venue_id &&
         left.instrument_id == right.instrument_id && left.side == right.side &&
         left.quantity_lots == right.quantity_lots &&
         left.price_ticks == right.price_ticks;
}

void ExecutionFactLedger::clear() {
  std::lock_guard lock(mutex_);
  facts_.clear();
  highest_sequences_.clear();
  executions_.clear();
  cancel_facts_.clear();
}

bool ExecutionFactLedger::has_execution(const TradeReportV1& report) const {
  std::lock_guard lock(mutex_);
  return executions_.contains(execution_key(report));
}

AppendStatus ExecutionFactLedger::append(const TradeReportV1& report) {
  return append_internal(report, true);
}

AppendStatus ExecutionFactLedger::append_internal(const TradeReportV1& report,
                                                  bool enforce_contiguity) {
  std::lock_guard lock(mutex_);
  const auto key = event_key(report.envelope);
  if (cancel_facts_.contains(key)) return AppendStatus::IdentityConflict;
  const auto existing = facts_.find(key);
  if (existing != facts_.end()) {
    return identical(existing->second, report) ? AppendStatus::Replay
                                                : AppendStatus::IdentityConflict;
  }
  if (!valid(report)) {
    return AppendStatus::Invalid;
  }

  const auto stream = stream_key(report.envelope);
  const auto previous = highest_sequences_.find(stream);
  const auto highest_sequence = previous == highest_sequences_.end() ? 0 : previous->second;
  if (report.envelope.producer_sequence <= highest_sequence) {
    return AppendStatus::OutOfOrder;
  }
  if (enforce_contiguity && highest_sequence != 0 &&
      report.envelope.producer_sequence - highest_sequence > 1) {
    return AppendStatus::SequenceGap;
  }

  const auto [execution, added] = executions_.insert(execution_key(report));
  if (!added) return AppendStatus::ExecutionConflict;

  // Advance the stream last. A failed allocation must leave the same
  // event, execution and sequence available for a retry.
  auto fact = facts_.end();
  try {
    fact = facts_.emplace(key, report).first;
    highest_sequences_.insert_or_assign(previous, stream, report.envelope.producer_sequence);
  } catch (...) {
    if (fact != facts_.end()) facts_.erase(fact);
    executions_.erase(execution);
    throw;
  }
  return AppendStatus::Added;
}

std::optional<TradeReportV1> ExecutionFactLedger::find(
    const runtime::EventIdentityV1& identity) const {
  std::lock_guard lock(mutex_);
  const auto found = facts_.find(
      {identity.tenant_id, identity.producer_id, identity.partition_key,
       identity.event_id});
  if (found == facts_.end()) {
    return std::nullopt;
  }
  return found->second;
}

std::size_t ExecutionFactLedger::size() const {
  std::lock_guard lock(mutex_);
  return facts_.size();
}

std::vector<TradeReportV1> ExecutionFactLedger::snapshot() const {
  std::lock_guard lock(mutex_);
  std::vector<TradeReportV1> result;
  result.reserve(facts_.size());
  for (const auto& [identity, report] : facts_) {
    (void)identity;
    result.push_back(report);
  }
  return result;
}

AppendStatus ExecutionFactLedger::append_cancel_internal(
    const contracts::ExternalCancelConfirmedV1& fact) {
  std::lock_guard lock(mutex_);
  const auto key=event_key(fact.envelope);
  const auto prior=cancel_facts_.find(key);
  if (prior!=cancel_facts_.end())
    return prior->second==fact ? AppendStatus::Replay :
                                AppendStatus::IdentityConflict;
  if (facts_.contains(key)) return AppendStatus::IdentityConflict;
  if (!fact.valid()) return AppendStatus::Invalid;
  for (const auto& [identity,stored]:cancel_facts_) {
    (void)identity;
    if (stored.envelope.tenant_id==fact.envelope.tenant_id &&
        stored.venue_id==fact.venue_id &&
        stored.venue_session_id==fact.venue_session_id &&
        stored.cancel_ack_id==fact.cancel_ack_id)
      return AppendStatus::ExecutionConflict;
  }
  cancel_facts_.emplace(key,fact);
  return AppendStatus::Added;
}

std::vector<contracts::ExternalCancelConfirmedV1>
ExecutionFactLedger::cancel_snapshot() const {
  std::lock_guard lock(mutex_);
  std::vector<contracts::ExternalCancelConfirmedV1> result;
  result.reserve(cancel_facts_.size());
  for (const auto& [identity,fact]:cancel_facts_) {
    (void)identity;
    result.push_back(fact);
  }
  return result;
}

} // namespace gtrader::execution

#pragma once
#include <gtrader/execution/correction_v2.hpp>
#include <gtrader/execution/fact_ledger.hpp>

namespace gtrader::settlement {

// A local read value, not a clearing message or an external ACK.
struct SettlementExecutionLineV1 {
  execution::TradeReportV1 original{};
  std::uint64_t source_epoch{};
  std::uint64_t effective_lots{};
  // Empty after Reverse; the original immutable price remains in original.
  std::optional<std::int64_t> effective_price_ticks;
  std::optional<execution::ExecutionCorrectionV2> correction;
  // Derived from verified owner rows for amended external orders only.
  // The limit is per execution, the final total covers all sibling fills.
  // Neither field is part of the durable execution or receipt format.
  std::int64_t fill_limit_ticks{};
  std::uint64_t final_order_lots{};
};

// Apply a validated, consecutive correction while retaining the immutable
// original execution. Both the journal reader and cold memory projection
// use the same target binding and effective price convention.
inline bool apply_settlement_correction_v1(SettlementExecutionLineV1& line,
    const execution::ExecutionCorrectionV2& change,bool history=false) {
  const auto& trade=line.original;
  const auto& event=trade.envelope;
  const execution::ExecutionTargetKeyV2 target{event.tenant_id,trade.venue_id,
                                              trade.venue_session_id,trade.execution_id};
  const execution::SourceEventKeyV2 source{event.tenant_id,event.producer_id,
      event.partition_key,line.source_epoch,event.event_id};
  const auto prior=line.correction ? line.correction->revision : 0;
  if (!execution::ExecutionCorrectionLedgerV2::valid_revision(change,history) ||
      (history && line.correction && line.correction->kind==execution::CorrectionKindV2::Reverse) ||
      change.target.tie()!=target.tie() || change.target_source_key.tie()!=source.tie() ||
      change.predecessor_revision!=prior || prior==UINT64_MAX || change.revision!=prior+1)
    return false;
  if (change.kind==execution::CorrectionKindV2::Reverse && !change.replacement) {
    line.effective_lots=0;
    line.effective_price_ticks.reset();
  } else if (change.kind==execution::CorrectionKindV2::Replace && change.replacement) {
    const auto& next=*change.replacement;
    if (next.order_id!=trade.order_id || next.order_revision!=trade.order_revision ||
        next.side!=trade.side || next.instrument_id!=trade.instrument_id ||
        next.account_id!=trade.account_id ||
        (line.fill_limit_ticks && !contracts::within_positive_limit_v1(
            trade.side,line.fill_limit_ticks,next.price_ticks))) return false;
    line.effective_lots=next.quantity_lots;
    line.effective_price_ticks=change.replacement->price_ticks;
  } else return false;
  line.correction=change;
  return true;
}

} // namespace gtrader::settlement

#include <gtrader/settlement/settlement_handoff_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <limits>
#include <map>
#include <tuple>
#include <utility>

namespace gtrader::settlement {
namespace {
using ExecutionKey=std::tuple<std::uint64_t,std::uint64_t,
                              std::uint64_t,std::uint64_t>;
using PositionKey=std::tuple<std::uint64_t,std::uint64_t,std::uint64_t>;
ExecutionKey key(const execution::TradeReportV1& fact) {
  return {fact.envelope.tenant_id,fact.venue_id,
          fact.venue_session_id,fact.execution_id};
}
ExecutionKey key(const execution::ExecutionCorrectionV2& correction) {
  return {correction.target.tenant_id,correction.target.venue_id,
          correction.target.venue_session_id,correction.target.execution_id};
}
bool add(std::map<PositionKey,std::int64_t>& totals,
         const SettlementExecutionLineV1& line) {
  if (line.effective_lots>
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
    return false;
  const auto quantity=static_cast<std::int64_t>(line.effective_lots);
  const auto change=line.original.side==contracts::Side::Buy
      ? quantity : -quantity;
  auto& total=totals[{line.original.envelope.tenant_id,
                      line.original.account_id,line.original.instrument_id}];
  if ((change>0 && total>std::numeric_limits<std::int64_t>::max()-change) ||
      (change<0 && total<std::numeric_limits<std::int64_t>::min()-change))
    return false;
  total+=change;
  return true;
}
} // namespace

std::optional<SettlementFactHandoffV1> SettlementFactHandoffV1::read(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const positions::DurablePositionCheckpointV2& position_checkpoint,
    const std::vector<positions::CorrectionSourceLocationV2>& corrections,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const std::vector<positions::OpenedCorrectionSourceV2>&
        opened_corrections) {
  runtime::RetirementPublicationFenceV1 publication_guard;
  if (corrections.size()!=opened_corrections.size() ||
      !position_checkpoint.verify(manifest,registry,oms,corrections,sources,
                                  opened_corrections))
    return std::nullopt;
  const auto checkpoint_cut=position_checkpoint.validated_checkpoint_file_cut();
  const auto oms_cut=oms.journal_position();
  const auto projected=positions::PositionDeltaProjectionV2::rebuild_opened(
      manifest,registry,oms,corrections,sources,opened_corrections);
  if (!checkpoint_cut || !oms_cut || !projected ||
      !projected->snapshot_token()) return std::nullopt;

  std::map<ExecutionKey,SettlementExecutionLineV1> records;
  for (const auto* source:sources) {
    if (!source) return std::nullopt;
    for (const auto& fact:source->ledger().snapshot()) {
      if (!records.emplace(key(fact),SettlementExecutionLineV1{
              fact,source->stream().epoch,fact.quantity_lots,
              fact.price_ticks,{}}).second)
        return std::nullopt;
    }
  }
  for (const auto& opened:opened_corrections) {
    if (!opened.journal || opened.journal->records().size()!=1)
      return std::nullopt;
    const auto& correction=opened.journal->records().front();
    const auto found=records.find(key(correction));
    if (found==records.end() || found->second.correction)
      return std::nullopt;
    auto& line=found->second;
    const auto& original=line.original;
    if (correction.target_source_key.tie()!=
        execution::SourceEventKeyV2{original.envelope.tenant_id,
            original.envelope.producer_id,original.envelope.partition_key,
            line.source_epoch,original.envelope.event_id}.tie())
      return std::nullopt;
    if (correction.kind==execution::CorrectionKindV2::Reverse) {
      line.effective_lots=0;
      line.effective_price_ticks.reset();
    } else if (correction.kind==execution::CorrectionKindV2::Replace &&
               correction.replacement) {
      line.effective_lots=correction.replacement->quantity_lots;
      line.effective_price_ticks=correction.replacement->price_ticks;
    } else {
      return std::nullopt;
    }
    line.correction=correction;
  }

  std::map<PositionKey,std::int64_t> totals;
  SettlementFactHandoffV1 result;
  result.lines_.reserve(records.size());
  for (auto& [id,line]:records) {
    (void)id;
    if (!add(totals,line)) return std::nullopt;
    result.lines_.push_back(std::move(line));
  }
  const auto projected_totals=projected->lots_snapshot();
  if (!projected_totals ||
      std::vector<std::pair<PositionKey,std::int64_t>>(
          totals.begin(),totals.end())!=*projected_totals ||
      !position_checkpoint.verify(manifest,registry,oms,corrections,sources,
                                  opened_corrections) ||
      position_checkpoint.validated_checkpoint_file_cut()!=checkpoint_cut ||
      oms.journal_position()!=oms_cut)
    return std::nullopt;
  result.token_=*projected->snapshot_token();
  result.checkpoint_cut_=*checkpoint_cut;
  return result;
}

} // namespace gtrader::settlement

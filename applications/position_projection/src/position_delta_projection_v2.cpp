#include <gtrader/positions/position_delta_projection_v2.hpp>

#include <algorithm>
#include <limits>

namespace gtrader::positions {

std::optional<PositionDeltaProjectionV2> PositionDeltaProjectionV2::rebuild(
    const execution::ExecutionIngressJournal& ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    const oms::DurableReservationLedger& oms) {
  return rebuild_checked(ingress,corrections,oms,nullptr);
}
std::optional<PositionDeltaProjectionV2> PositionDeltaProjectionV2::rebuild(
    const execution::ExecutionIngressJournal& ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableCorrectionRecoveryV2& checkpoint) {
  return rebuild_checked(ingress,corrections,oms,&checkpoint);
}
std::optional<PositionDeltaProjectionV2> PositionDeltaProjectionV2::rebuild_checked(
    const execution::ExecutionIngressJournal& ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableCorrectionRecoveryV2* checkpoint) {
  if (!ingress.healthy() || !corrections.healthy() || !oms.healthy() ||
      !ingress.path_identity_matches() ||
      !corrections.path_identity_matches() ||
      !oms.path_identity_matches())
    return std::nullopt;
  const auto stream=ingress.stream();
  execution::ExecutionCorrectionLedgerV2 chains;
  const auto facts=ingress.ledger().snapshot();
  for (const auto& fact:facts) {
    if (fact.envelope.tenant_id!=stream.tenant_id ||
        fact.envelope.producer_id!=stream.producer_id ||
        fact.envelope.partition_key!=stream.partition_key ||
        chains.append_original(
            {fact.envelope.tenant_id,fact.venue_id,
             fact.venue_session_id,fact.execution_id},
            fact.quantity_lots,
            {fact.envelope.tenant_id,fact.envelope.producer_id,
             fact.envelope.partition_key,stream.epoch,
             fact.envelope.event_id})!=execution::CorrectionStatusV2::Applied)
      return std::nullopt;
  }
  if (corrections.replay_into(chains)!=execution::CorrectionStatusV2::Applied)
    return std::nullopt;
  if (ingress.raw_corrections().size()!=corrections.records().size())
    return std::nullopt;
  const auto classified=ingress.last_classified_sequence();
  const auto durable=ingress.last_durable_sequence();
  if (corrections.records().empty()) {
    if (classified!=durable) return std::nullopt;
  } else {
    const auto correction_sequence=corrections.records().front().producer_sequence;
    if (correction_sequence==0 ||
        classified==std::numeric_limits<std::uint64_t>::max() ||
        classified+1!=correction_sequence || durable!=correction_sequence)
      return std::nullopt;
  }
  if (!corrections.records().empty() &&
      (!checkpoint || !checkpoint->checkpointed() ||
       !checkpoint->path_identity_matches() ||
       corrections.records().size()!=1)) return std::nullopt;
  for (const auto& correction:corrections.records()) {
    const auto& binding=checkpoint->binding();
    if (binding.correction_file.device &&
        !corrections.matches_file_identity(binding.correction_file))
      return std::nullopt;
    if (binding.target.tie()!=correction.target.tie() ||
        binding.correction_id!=correction.correction_id ||
        binding.correction_source.tie()!=correction.source_key.tie() ||
        binding.original_source.tie()!=correction.target_source_key.tie())
      return std::nullopt;
    const auto& raw=ingress.raw_corrections();
    if (std::none_of(raw.begin(),raw.end(),[&](const auto& event) {
          return event.tie()==correction.tie();
        })) return std::nullopt;
    const auto fact=std::find_if(facts.begin(),facts.end(),[&](const auto& value) {
      return value.envelope.tenant_id==correction.tenant_id &&
             value.venue_id==correction.venue_id &&
             value.venue_session_id==correction.target.venue_session_id &&
             value.execution_id==correction.target.execution_id;
    });
    if (fact==facts.end()) return std::nullopt;
    if (correction.kind==execution::CorrectionKindV2::Replace) {
      if (!correction.replacement ||
          correction.replacement->account_id!=fact->account_id ||
          correction.replacement->instrument_id!=fact->instrument_id ||
          correction.replacement->side!=fact->side ||
          correction.replacement->order_id!=fact->order_id ||
          correction.replacement->order_revision!=fact->order_revision ||
          !oms.external_replacement_recorded(
              binding.oms_command_id,correction.tenant_id,
              correction.venue_id,correction.target.venue_session_id,
              correction.target.execution_id,correction.correction_id,
              fact->quantity_lots,fact->price_ticks,*correction.replacement))
        return std::nullopt;
    } else if (!oms.external_reverse_recorded(
                   correction.tenant_id,correction.target.execution_id,
                   correction.correction_id,fact->quantity_lots,
                   fact->order_id,fact->order_revision,fact->account_id,
                   fact->venue_id,fact->instrument_id,fact->side,
                   fact->venue_session_id)) return std::nullopt;
  }
  PositionDeltaProjectionV2 result;
  for (const auto& fact:facts) {
    const auto effective=chains.effective_lots(
        {fact.envelope.tenant_id,fact.venue_id,
         fact.venue_session_id,fact.execution_id});
    if (!effective ||
        *effective>static_cast<std::uint64_t>(
            std::numeric_limits<std::int64_t>::max())) return std::nullopt;
    const auto lots=static_cast<std::int64_t>(*effective);
    const auto change=fact.side==contracts::Side::Buy ? lots : -lots;
    auto& current=result.deltas_[{fact.envelope.tenant_id,
                                  fact.account_id,fact.instrument_id}];
    if ((change>0 && current>std::numeric_limits<std::int64_t>::max()-change) ||
        (change<0 && current<std::numeric_limits<std::int64_t>::min()-change))
      return std::nullopt;
    current+=change;
  }
  if (!ingress.path_identity_matches() ||
      !corrections.path_identity_matches() ||
      !oms.path_identity_matches() ||
      ingress.last_classified_sequence()!=classified ||
      ingress.last_durable_sequence()!=durable ||
      (checkpoint && !checkpoint->path_identity_matches()))
    return std::nullopt;
  return result;
}
std::optional<std::int64_t> PositionDeltaProjectionV2::delta_lots(
    std::uint64_t tenant,std::uint64_t account,
    std::uint64_t instrument) const {
  const auto it=deltas_.find({tenant,account,instrument});
  if (it==deltas_.end()) return std::nullopt;
  return it->second;
}

} // namespace gtrader::positions

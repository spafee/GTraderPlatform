#include <gtrader/positions/position_delta_projection_v2.hpp>

#include <algorithm>
#include <limits>

namespace gtrader::positions {

std::optional<PositionDeltaProjectionV2> PositionDeltaProjectionV2::rebuild(
    const execution::ExecutionIngressJournal& ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    const oms::DurableReservationLedger& oms) {
  if (!ingress.healthy() || !corrections.healthy() || !oms.healthy())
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
  for (const auto& correction:corrections.records()) {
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
    if (fact==facts.end() || !oms.external_reverse_recorded(
            correction.tenant_id,correction.target.execution_id,
            correction.correction_id,fact->quantity_lots,
            fact->order_id,fact->order_revision,fact->account_id,
            fact->venue_id,fact->instrument_id,fact->side,
            fact->venue_session_id))
      return std::nullopt;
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

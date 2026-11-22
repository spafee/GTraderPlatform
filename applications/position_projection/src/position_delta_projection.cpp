#include <gtrader/positions/position_delta_projection.hpp>

#include <limits>

namespace gtrader::positions {

std::optional<PositionDeltaProjectionV1> PositionDeltaProjectionV1::rebuild(
    const execution::ExecutionIngressJournal& ingress) {
  if (!ingress.healthy()) return std::nullopt;
  PositionDeltaProjectionV1 projection;
  const auto facts=ingress.ledger().snapshot();
  for (const auto& fact : facts) {
    if (fact.quantity_lots >
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
      return std::nullopt;
    const auto lots=static_cast<std::int64_t>(fact.quantity_lots);
    const auto change=fact.side==contracts::Side::Buy ? lots : -lots;
    const Key key{fact.envelope.tenant_id,fact.account_id,fact.instrument_id};
    auto& current=projection.deltas_[key];
    if ((change>0 && current>std::numeric_limits<std::int64_t>::max()-change) ||
        (change<0 && current<std::numeric_limits<std::int64_t>::min()-change))
      return std::nullopt;
    current+=change;
  }
  projection.source_fact_count_=facts.size();
  projection.source_sequence_=ingress.last_classified_sequence();
  return projection;
}

std::optional<std::int64_t> PositionDeltaProjectionV1::delta_lots(
    std::uint64_t tenant_id, std::uint64_t account_id,
    std::uint64_t instrument_id) const {
  const auto found=deltas_.find({tenant_id,account_id,instrument_id});
  if (found==deltas_.end()) return std::nullopt;
  return found->second;
}

} // namespace gtrader::positions

#pragma once

#include <gtrader/gateway_sim/simulated_producer_epoch_v1.hpp>
#include <gtrader/positions/durable_position_checkpoint_v2.hpp>
#include <gtrader/risk/durable_risk_consumer_checkpoint_v1.hpp>

#include <cstdint>
#include <optional>
#include <vector>

namespace gtrader::source_retirement {

// All inputs are owned by the caller and remain open through capture. This is
// a local preflight cut, not a durable transition or retirement authorization.
struct RetirementReadinessInputsV1 {
  const execution_flow::DurableSourceManifestV1& manifest;
  const execution_flow::DurableIngressSourceRegistry& registry;
  const execution::ExecutionIngressJournal& retiring_source;
  const gateway_sim::SimulatedTerminalCandidateV1& terminal;
  const gateway_sim::SimulatedProducerEpochV1& producer;
  const oms::DurableReservationLedger& oms;
  const risk::DurableQuantityRiskLedgerV1& risk;
  const risk::DurableRiskConsumerCheckpointV1& risk_checkpoint;
  const positions::DurablePositionCheckpointV2& position_checkpoint;
  std::vector<const execution::ExecutionIngressJournal*> sources;
  risk::RiskCorrectionCheckpointInputsV1 risk_corrections;
  std::vector<positions::CorrectionSourceLocationV2> position_corrections;
};

class RetirementReadinessV1 {
  std::vector<std::uint8_t> evidence_;

public:
  [[nodiscard]] static std::optional<RetirementReadinessV1> capture(
      const RetirementReadinessInputsV1& inputs);
  [[nodiscard]] bool matches_exact(
      const RetirementReadinessInputsV1& inputs) const;
  [[nodiscard]] const std::vector<std::uint8_t>& evidence() const noexcept {
    return evidence_;
  }
};

} // namespace gtrader::source_retirement

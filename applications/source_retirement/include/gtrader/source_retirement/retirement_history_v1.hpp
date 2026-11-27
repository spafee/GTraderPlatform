#pragma once

#include <gtrader/source_retirement/retirement_transition_v1.hpp>

namespace gtrader::source_retirement {

struct RetirementHistoryInputsV1 {
  const execution_flow::DurableSourceManifestV1& predecessor;
  const execution_flow::DurableIngressSourceRegistry& registry;
  const execution::ExecutionIngressJournal& retiring_source;
  const gateway_sim::SimulatedTerminalCandidateV1& terminal;
  const gateway_sim::SimulatedProducerEpochV1& producer;
  std::vector<const execution::ExecutionIngressJournal*> current_sources;
};

// Confirms that the immutable retirement evidence remains a valid historical
// prefix. It does not certify a current Position/Risk quantity or active set.
[[nodiscard]] bool validates_retirement_history_v1(
    const DurableRetirementTransitionV1& transition,
    const RetirementHistoryInputsV1& inputs);

} // namespace gtrader::source_retirement

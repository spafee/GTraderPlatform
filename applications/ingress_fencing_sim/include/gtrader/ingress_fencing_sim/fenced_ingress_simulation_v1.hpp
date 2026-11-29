#pragma once

#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/runtime/simulated_epoch_fence_v1.hpp>

#include <functional>
#include <optional>

namespace gtrader::ingress_fencing_sim {

// Offline two-log protocol model. Never connects to a Gateway or venue.
// Adapter operations are serialized within this process. Direct Journal
// access must follow ExecutionIngressJournal's external-serialization contract.
class FencedIngressSimulationV1 {
  runtime::SimulatedEpochFenceV1& authority_;
  execution::ExecutionIngressJournal& journal_;
  runtime::SimulatedFenceSourceBindingV1 source_;
  std::function<void()> after_ingress_hook_;
  bool available_{true};

  [[nodiscard]] bool source_matches() const;

public:
  FencedIngressSimulationV1(
      runtime::SimulatedEpochFenceV1& authority,
      execution::ExecutionIngressJournal& journal,
      runtime::SimulatedFenceSourceBindingV1 source,
      std::function<void()> after_ingress_hook={});

  [[nodiscard]] std::optional<runtime::SimulatedFenceTokenV1>
  grant(std::uint64_t owner_id);
  [[nodiscard]] runtime::SimulatedFenceSubmitV1 commit(
      const runtime::SimulatedFenceTokenV1& token,
      const execution::TradeReportV1& report);
};

} // namespace gtrader::ingress_fencing_sim

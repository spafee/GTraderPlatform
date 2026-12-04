#pragma once

#include <gtrader/execution_flow/internal_pair_route_v1.hpp>

#include <utility>

namespace gtrader::ems {

// The EMS-owned offline acceptance entry point. The execution-flow module
// can verify this proof but cannot issue a new internal route decision.
class DurableInternalPairRouteOwnerV1 {
  execution_flow::DurableInternalPairRouteV1 storage_;

public:
  explicit DurableInternalPairRouteOwnerV1(std::filesystem::path path,
      execution_flow::InternalPairRouteOpenModeV1 mode=
          execution_flow::InternalPairRouteOpenModeV1::CreateIfMissing,
      std::function<int(int)> sync={})
      :storage_(std::move(path),mode,std::move(sync)) {}

  [[nodiscard]] bool healthy() const noexcept { return storage_.healthy(); }
  [[nodiscard]] execution_flow::InternalPairRouteStatusV1 status() const noexcept {
    return storage_.status();
  }
  [[nodiscard]] std::optional<execution_flow::InternalPairRouteCutV1>
  capture_cut() const { return storage_.capture_cut(); }
  [[nodiscard]] bool accept(const execution_flow::PairBindingV3& binding,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution::ExecutionIngressJournal& buy_ingress,
      const execution::ExecutionIngressJournal& sell_ingress) {
    return storage_.accept(binding,oms,registry,buy_ingress,sell_ingress);
  }
  [[nodiscard]] const execution_flow::DurableInternalPairRouteV1& proof()
      const noexcept { return storage_; }
};

} // namespace gtrader::ems

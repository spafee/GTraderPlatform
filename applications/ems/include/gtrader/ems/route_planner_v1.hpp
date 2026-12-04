#pragma once

#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/execution_flow/source_registry.hpp>

#include <cstdint>
#include <optional>

namespace gtrader::execution_flow {
class DurableSourceManifestV1;
}

namespace gtrader::ems {
class DurableRouteOutboxV1;
class CrossingGro2RouteOutboxV1;

// Pure simulation plan. No venue send capability or Gateway session state.
struct RoutePlanV1 {
  std::uint64_t plan_id{},intent_id{},tenant_id{},account_id{};
  std::uint64_t order_id{},order_revision{},reservation_id{};
  std::uint64_t venue_id{},instrument_id{},lots{},risk_token{};
  contracts::Side side{};
  std::int64_t limit_price_ticks{};
  std::uint64_t expected_venue_session_id{};
  bool operator==(const RoutePlanV1&) const = default;
};

class RoutePlannerV1 {
  friend class DurableRouteOutboxV1;
  friend class CrossingGro2RouteOutboxV1;
  [[nodiscard]] static std::optional<RoutePlanV1> plan(
      std::uint64_t plan_id,const contracts::ExecutionIntentV1& intent,
      const risk::AdmissionV1& admission,
      risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      std::uint64_t order_id,std::uint64_t order_revision,
      std::uint64_t reservation_id,
      std::optional<oms::ExternalRouteKindV1> required_route);
  [[nodiscard]] static bool verifies_bound(
      const RoutePlanV1& plan,const contracts::ExecutionIntentV1& intent,
      const risk::AdmissionV1& admission,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      std::optional<oms::ExternalRouteKindV1> required_route);
public:
  [[nodiscard]] static std::optional<RoutePlanV1> plan(
      std::uint64_t plan_id,const contracts::ExecutionIntentV1& intent,
      const risk::AdmissionV1& admission,
      risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      std::uint64_t order_id,std::uint64_t order_revision,
      std::uint64_t reservation_id);

  // Recheck a previously persisted plan without writing another Risk binding.
  [[nodiscard]] static bool verifies_bound(
      const RoutePlanV1& plan,const contracts::ExecutionIntentV1& intent,
      const risk::AdmissionV1& admission,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources);
};

} // namespace gtrader::ems

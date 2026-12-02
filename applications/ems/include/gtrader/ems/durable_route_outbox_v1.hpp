#pragma once

#include <gtrader/ems/route_planner_v1.hpp>
#include <gtrader/market_reference/durable_market_reference_v1.hpp>
#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <array>

namespace gtrader::ems {

enum class OutboxOpenModeV1 : std::uint8_t { CreateIfMissing, RecoverExisting };
enum class OutboxStatusV1 : std::uint8_t {
  Ready, WriterBusy, Missing, Corrupt, IoError
};
enum class RouteHandoffStateV1 : std::uint8_t { Ready, HandoffUnknown };
enum class OutboxEnqueueStatusV1 : std::uint8_t {
  Ready, Replay, Conflict, Unavailable, IoError, HotPathForbidden
};
enum class OutboxClaimStatusV1 : std::uint8_t {
  Claimed, Unknown, Missing, Unavailable, IoError, HotPathForbidden
};
struct OutboxClaimV1 {
  OutboxClaimStatusV1 status{OutboxClaimStatusV1::Unavailable};
  std::optional<RoutePlanV1> plan;
};

// Local single-writer WAL for simulator handoff only. An Unknown entry cannot
// be claimed again, including after recovery.
class DurableRouteOutboxV1 {
  enum class ReadyKind : std::uint8_t { Legacy=1,Reference=3,Decision=4 };
  struct Entry {
    RoutePlanV1 plan;
    contracts::ExecutionIntentV1 intent;
    risk::AdmissionV1 admission;
    RouteHandoffStateV1 state{RouteHandoffStateV1::Ready};
    std::optional<std::array<std::uint64_t,6>> reference_binding;
    ReadyKind kind{ReadyKind::Legacy};
  };
  std::filesystem::path path_;
  int descriptor_{-1};
  int owner_pid_{};
  OutboxStatusV1 status_{OutboxStatusV1::IoError};
  std::map<std::uint64_t,Entry> entries_;
  std::function<int(int)> sync_;

  void fail(OutboxStatusV1 status) noexcept;
  void recover();
  [[nodiscard]] bool append_ready(const Entry& entry);
  [[nodiscard]] bool append_unknown(std::uint64_t plan_id);
  [[nodiscard]] bool writable() const noexcept;

public:
  explicit DurableRouteOutboxV1(std::filesystem::path path,
      OutboxOpenModeV1 mode=OutboxOpenModeV1::CreateIfMissing,
      std::function<int(int)> sync={});
  ~DurableRouteOutboxV1();
  DurableRouteOutboxV1(const DurableRouteOutboxV1&)=delete;
  DurableRouteOutboxV1& operator=(const DurableRouteOutboxV1&)=delete;

  [[nodiscard]] bool healthy() const noexcept {
    return status_==OutboxStatusV1::Ready && path_identity_matches();
  }
  [[nodiscard]] OutboxStatusV1 status() const noexcept { return status_; }
  [[nodiscard]] bool path_identity_matches() const noexcept;
  [[nodiscard]] std::optional<RouteHandoffStateV1> state(
      std::uint64_t plan_id) const noexcept;
  [[nodiscard]] OutboxEnqueueStatusV1 enqueue(
      std::uint64_t plan_id,const contracts::ExecutionIntentV1& intent,
      const risk::AdmissionV1& admission,
      risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      std::uint64_t order_id,std::uint64_t order_revision,
      std::uint64_t reservation_id);
  [[nodiscard]] OutboxEnqueueStatusV1 enqueue_bound(
      std::uint64_t plan_id,const contracts::ExecutionIntentV1& intent,
      const risk::AdmissionV1& admission,
      risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      std::uint64_t order_id,std::uint64_t order_revision,
      std::uint64_t reservation_id,
      const market_reference::TrustedMarketReferenceCutV1& cut);
  [[nodiscard]] OutboxEnqueueStatusV1 enqueue_decision_bound(
      std::uint64_t plan_id,const contracts::ExecutionIntentV1& intent,
      const risk::AdmissionV1& admission,
      risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      std::uint64_t order_id,std::uint64_t order_revision,
      std::uint64_t reservation_id,
      const market_reference::TrustedMarketReferenceCutV1& cut,
      const strategy_sim::DurableQuoteDecisionV1& decisions,
      const strategy_sim::DurableCandidateReceiptV1& receipt);
  [[nodiscard]] OutboxClaimV1 claim(
      std::uint64_t plan_id,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources);
  [[nodiscard]] OutboxClaimV1 claim_bound(
      std::uint64_t plan_id,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      const market_reference::TrustedMarketReferenceCutV1& cut);
  [[nodiscard]] OutboxClaimV1 claim_decision_bound(
      std::uint64_t plan_id,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      const market_reference::TrustedMarketReferenceCutV1& cut,
      const strategy_sim::DurableQuoteDecisionV1& decisions,
      const strategy_sim::DurableCandidateReceiptV1& receipt);
};

} // namespace gtrader::ems

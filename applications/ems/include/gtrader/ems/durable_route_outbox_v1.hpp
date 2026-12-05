#pragma once

#include <gtrader/ems/route_planner_v1.hpp>
#include <gtrader/ems/crossing_route_owner_v1.hpp>
#include <gtrader/ems/crossing_hold_handoff_v1.hpp>
#include <gtrader/execution_flow/durable_pair_recovery.hpp>
#include <gtrader/execution_flow/internal_pair_route_v1.hpp>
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
  enum class ReadyKind : std::uint8_t {
    Legacy=1,Reference=3,Decision=4,Crossing=6
  };
  struct Entry {
    RoutePlanV1 plan;
    contracts::ExecutionIntentV1 intent;
    risk::AdmissionV1 admission;
    RouteHandoffStateV1 state{RouteHandoffStateV1::Ready};
    std::optional<std::array<std::uint64_t,6>> reference_binding;
    ReadyKind kind{ReadyKind::Legacy};
    std::optional<execution::IngressStreamV1> expected_stream;
    std::optional<std::array<std::uint64_t,5>> crossing_oms_cut;
    std::optional<std::array<std::uint64_t,5>> crossing_risk_cut;
    std::optional<std::array<std::uint64_t,5>> crossing_registry_cut;
    std::optional<std::array<std::uint64_t,5>> crossing_manifest_cut;
    std::optional<std::array<std::uint64_t,5>> crossing_pair_cut;
    std::optional<std::array<std::uint64_t,5>> crossing_internal_route_cut;
    std::optional<std::array<std::uint64_t,5>> crossing_buy_source_cut;
    std::optional<std::array<std::uint64_t,5>> crossing_sell_source_cut;
    std::optional<CrossingHoldHandoffWitnessV1> crossing_handoff;
  };
  std::filesystem::path path_;
  int descriptor_{-1};
  int owner_pid_{};
  OutboxStatusV1 status_{OutboxStatusV1::IoError};
  std::uint64_t journal_bytes_{};
  std::uint32_t journal_crc_{};
  std::map<std::uint64_t,Entry> entries_;
  std::function<int(int)> sync_;

  void fail(OutboxStatusV1 status) noexcept;
  void recover();
  [[nodiscard]] bool append_record(std::uint16_t type,
      const std::array<std::uint64_t,32>& fields);
  [[nodiscard]] bool append_ready(const Entry& entry);
  [[nodiscard]] bool append_unknown(std::uint64_t plan_id);
  [[nodiscard]] bool writable() const noexcept;
  [[nodiscard]] bool capture_cut() noexcept;
  [[nodiscard]] bool cut_matches() const noexcept;
  [[nodiscard]] static std::optional<CrossingHoldHandoffPayloadV1>
  crossing_payload(const Entry& entry);
  [[nodiscard]] std::optional<CrossingHoldHandoffPayloadV1>
  verify_crossing_handoff(
      std::uint64_t plan_id,const oms::DurableReservationLedger& oms,
      const CrossingRouteOwnerV1& owner,const std::filesystem::path& risk_path,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::DurableSourceManifestV1& manifest,
      const std::filesystem::path& pair_path,
      const std::filesystem::path& internal_route_path) const noexcept;
  [[nodiscard]] bool report_matches(std::uint64_t plan_id,
      const execution::TradeReportV1& report,
      const execution::IngressStreamV1& source,bool crossing)
      const noexcept;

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
  // Persist the simulated venue session before Gateway claim. A changed
  // session under the same plan ID is a conflict, including after restart.
  [[nodiscard]] OutboxEnqueueStatusV1 bind_expected_session(
      std::uint64_t plan_id,std::uint64_t venue_session_id,
      const execution::IngressStreamV1& source,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry);
  [[nodiscard]] bool verifies_report(std::uint64_t plan_id,
      const execution::TradeReportV1& report,
      const execution::IngressStreamV1& source) const noexcept;
  [[nodiscard]] bool verifies_crossing_report(std::uint64_t plan_id,
      const execution::TradeReportV1& report,
      const execution::IngressStreamV1& source,
      const oms::DurableReservationLedger& oms,
      const CrossingRouteOwnerV1& owner,
      const std::filesystem::path& risk_path,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::DurableSourceManifestV1& manifest,
      const std::filesystem::path& pair_path,
      const std::filesystem::path& internal_route_path)
      const noexcept;
  // Ingress-only historical proof; economic publication uses the
  // Risk-aware overload below.
  [[nodiscard]] bool verifies_crossing_route(std::uint64_t plan_id,
      const oms::DurableReservationLedger& oms,
      const CrossingRouteOwnerV1& owner,
      const std::filesystem::path& risk_path,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::DurableSourceManifestV1& manifest,
      const std::filesystem::path& pair_path,
      const std::filesystem::path& internal_route_path) const noexcept;
  [[nodiscard]] bool verifies_crossing_route(std::uint64_t plan_id,
      const oms::DurableReservationLedger& oms,
      const CrossingRouteOwnerV1& owner,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::DurableSourceManifestV1& manifest,
      const std::filesystem::path& pair_path,
      const std::filesystem::path& internal_route_path) const noexcept;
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
  [[nodiscard]] OutboxEnqueueStatusV1 enqueue_crossing(
      std::uint64_t plan_id,const contracts::ExecutionIntentV1& intent,
      const risk::AdmissionV1& admission,
      risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      std::uint64_t order_id,std::uint64_t order_revision,
      std::uint64_t reservation_id,
      const CrossingRouteOwnerV1& owner,
      const CrossingRouteWitnessV1& witness);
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
  [[nodiscard]] OutboxClaimV1 claim_crossing(
      std::uint64_t plan_id,
      const risk::DurableQuantityRiskLedgerV1& risk,
      const oms::DurableReservationLedger& oms,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const execution_flow::OpenedIngressSourcesV1& sources,
      const CrossingRouteOwnerV1& owner,
      const CrossingRouteWitnessV1& witness,
      const std::filesystem::path& pair_path,
      const std::filesystem::path& internal_route_path);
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

#pragma once

#include <gtrader/ems/async_grc1_outbox_worker_v1.hpp>
#include <gtrader/execution_projection/owned_ingress_bridge_v1.hpp>
#include <gtrader/gateway_sim/async_simulated_gateway_v1.hpp>
#include <gtrader/gateway_sim/simulated_gateway_v1.hpp>
#include <gtrader/runtime/in_memory_partition_event_loop_v1.hpp>

#include <array>
#include <atomic>
#include <optional>
#include <span>
#include <thread>

namespace gtrader::execution_projection {

struct SimulationCommandDescriptorV1 {
  runtime::EventEnvelopeV1 event{};
  trading_sim::RiskOmsCommandV1 command{};
  std::uint64_t plan_id{};
  std::size_t evidence_index{};
  std::uint64_t venue_session_id{};
  execution::IngressStreamV1 stream{};
  std::uint64_t fill_sequence{},fill_event_id{},execution_id{},fill_lots{};
  std::int64_t fill_price_ticks{};
};

// Deterministic offline fault latch. Null in normal simulation runs.
struct OwnerDurableLoopHooksV1 {
  std::atomic<bool>* pause_after_admission{};
  std::atomic<bool>* entered_after_admission{};
};

enum class ReportProductionStateV1 : std::uint8_t { Open,Finished,Faulted };

// Offline consumer with borrowed, owner-bound ports. Descriptors and their
// backing storage must outlive the loop; no descriptor is built on a tick.
class OwnerDurableSimulationLoopV1 {
  static constexpr std::size_t kMaxDescriptors=8;
  runtime::InMemoryPartitionExecutorV1& executor_;
  trading_sim::CommitGateV1& gate_;
  ems::AsyncGrc1OutboxWorkerV1* outbox_;
  gateway_sim::AsyncSimulatedGatewayV1& gateway_;
  OwnedIngressBridgeV1& bridge_;
  AppliedIngressProjectionV1& projection_;
  runtime::BoundedSpscQueueV1<execution::TradeReportV1>& reports_;
  std::array<SimulationCommandDescriptorV1,kMaxDescriptors> descriptors_{};
  std::size_t descriptor_count_{};
  bool descriptors_valid_{};
  std::array<runtime::CompletionPortV1,5> ports_{};
  runtime::InMemoryPartitionEventLoopV1 loop_;
  const SimulationCommandDescriptorV1* active_{};
  std::optional<trading_sim::VerifiedRiskOmsCutV1> route_cut_;
  std::optional<trading_sim::VerifiedRiskOmsCutV1> last_cut_;
  std::optional<trading_sim::RiskOmsResultV1> last_business_;
  std::optional<ems::AsyncOutboxCompletionV1> last_outbox_;
  std::optional<execution::TradeReportV1> last_fill_;
  std::optional<ResolvedIngressEventV1> retained_projection_;
  std::uint64_t retained_projection_authority_generation_{1};
  std::optional<ApplyIngressResultV1> last_projection_;
  std::thread::id owner_{};
  std::atomic<std::uint64_t> submitted_commands_{};
  std::atomic<std::uint32_t> submit_state_{};
  std::atomic<ReportProductionStateV1> report_production_{
      ReportProductionStateV1::Open};
  OwnerDurableLoopHooksV1 hooks_{};
  std::uint64_t completed_commands_{},last_completed_event_id_{};
  std::array<std::uint64_t,kMaxDescriptors> completed_event_ids_{};
  bool route_submitted_{},stop_requested_{},faulted_{};

  static runtime::PartitionPrepareStatusV2 prepare(
      void*,const runtime::EventEnvelopeV1&) noexcept;
  static void commit(void*,const runtime::EventEnvelopeV1&) noexcept;
  static runtime::CompletionPollStatusV1 poll_gate(void*) noexcept;
  static runtime::CompletionPollStatusV1 poll_route(void*) noexcept;
  static runtime::CompletionPollStatusV1 poll_outbox(void*) noexcept;
  static runtime::CompletionPollStatusV1 poll_gateway(void*) noexcept;
  static runtime::CompletionPollStatusV1 poll_projection(void*) noexcept;
  static bool route_drained(void*) noexcept;
  static bool projection_drained(void*) noexcept;
  [[nodiscard]] const SimulationCommandDescriptorV1* find(
      const runtime::EventEnvelopeV1&) const noexcept;
public:
  OwnerDurableSimulationLoopV1(runtime::InMemoryPartitionExecutorV1& executor,
      trading_sim::CommitGateV1& gate,ems::AsyncGrc1OutboxWorkerV1& outbox,
      gateway_sim::AsyncSimulatedGatewayV1& gateway,OwnedIngressBridgeV1& bridge,
      AppliedIngressProjectionV1& projection,
      runtime::BoundedSpscQueueV1<execution::TradeReportV1>& reports,
      std::span<const SimulationCommandDescriptorV1> descriptors,
      OwnerDurableLoopHooksV1 hooks={}) noexcept;
  [[nodiscard]] bool bind_owner() noexcept;
  [[nodiscard]] runtime::PartitionSubmitStatusV1 try_submit(
      const runtime::EventEnvelopeV1&) noexcept;
  [[nodiscard]] runtime::EventLoopTickResultV1 tick() noexcept;
  // Owner-only. Keep ticking while admitted work and projection drain.
  // The Ingress producer must finish the bridge after all upstream reports
  // have been resolved and published. Worker joins stay outside the loop.
  [[nodiscard]] bool request_stop() noexcept;
  // The Ingress consumer uses Finished to know that report publication has
  // ended. It still needs to consume the queue and settle all upstream work.
  [[nodiscard]] ReportProductionStateV1 report_production() const noexcept {
    return report_production_.load(std::memory_order_acquire);
  }
  // Request quiescence and return false while an admitted submit or prior
  // command is unfinished. A later owner call may retire route polling before
  // the worker/source lease is destroyed. Projection may keep ticking.
  [[nodiscard]] bool retire_route_ports() noexcept;
  [[nodiscard]] bool faulted() const noexcept { return faulted_; }
  [[nodiscard]] const auto& last_verified_cut() const noexcept { return last_cut_; }
  [[nodiscard]] const auto& last_business_result() const noexcept { return last_business_; }
  [[nodiscard]] const auto& last_outbox_completion() const noexcept { return last_outbox_; }
  [[nodiscard]] const auto& last_fill() const noexcept { return last_fill_; }
  [[nodiscard]] const auto& last_projection_result() const noexcept { return last_projection_; }
  [[nodiscard]] std::uint64_t completed_commands() const noexcept {
    return completed_commands_;
  }
  [[nodiscard]] std::uint64_t last_completed_event_id() const noexcept {
    return last_completed_event_id_;
  }
  [[nodiscard]] std::uint64_t completed_event_id(std::size_t index) const noexcept {
    return index<completed_commands_ && index<completed_event_ids_.size() ?
        completed_event_ids_[index] : 0;
  }
};
}

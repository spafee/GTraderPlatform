#pragma once

#include <gtrader/execution_projection/grc2_commit_gate_v1.hpp>
#include <gtrader/gateway_sim/async_simulated_gateway_v1.hpp>
#include <gtrader/runtime/in_memory_partition_scheduler_v1.hpp>
#include <gtrader/runtime/in_process_message_bus_v1.hpp>
#include <gtrader/runtime/trading_application_host_v1.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>

namespace gtrader::execution_projection {

struct CausalSimulationCommandV1 {
  runtime::EventEnvelopeV1 event{};
  trading_sim::RiskOmsCommandV1 command{};
  std::uint64_t plan_id{};
  std::size_t candidate_index{};
  std::uint64_t venue_session_id{},fill_event_id{},execution_id{},fill_lots{};
  std::int64_t fill_price_ticks{};
  std::optional<strategy_sim::TrustedDurableCandidateReceiptV1> live_candidate{};
};

struct CausalSimulationCompletionV1 {
  std::uint64_t event_id{};
  trading_sim::RiskOmsResultV1 business{};
  std::optional<execution::TradeReportV1> fill;
  std::optional<ApplyIngressResultV1> projection;
  bool replayed{};
  std::optional<Grc2ReplayReservationV1> replay_reservation{};
};
struct CausalSimulationCorrectionV1 {
  runtime::EventEnvelopeV1 event{};
  execution::ExecutionCorrectionV2 correction{};
  std::uint64_t risk_token{};
};

enum class CausalSimulationStageV1 : std::uint8_t {
  SubmitSource,WaitSource,ApplySource,Idle,SubmitRisk,WaitRisk,SubmitReady,
  WaitReady,SubmitClaim,WaitClaim,WaitGateway,PublishTrade,SubmitTrade,
  WaitTrade,ApplyTrade,SubmitCorrection,WaitCorrection
};

struct CausalSimulationUnresolvedV1 {
  runtime::EventEnvelopeV1 event;
  CausalSimulationStageV1 stage;
};

struct CausalExecutionHostCallbacksV1 {
  void* context{};
  // Start and bind the Gateway, then initialize or recover storage and gate.
  bool (*prepare_workers)(void*) noexcept{};
  bool (*producer_quiesced)(void*) noexcept{};
  void (*report_stop)(void*,runtime::TradingApplicationExitV1,
      std::optional<CausalSimulationUnresolvedV1>) noexcept{};
  std::chrono::milliseconds source_bootstrap_timeout{};
};

// In a fresh offline partition the supplied source event establishes the
// first non-economic cut. Pass std::nullopt when continuing from an already
// applied source cut on the bound storage/projection owner thread, including
// after recovery or after a drained bounded owner adapter.
// Commands reference a recorded QD1 candidate and carry its fresh proof with
// live storage. Storage checks durable provenance and owns journal writes. Bind worker endpoints and initialize or recover the
// gate before binding the loop. It exclusively consumes storage and Gateway
// until Stopped or Faulted.
class OwnerCausalExecutionLoopV1 {
  using Phase=CausalSimulationStageV1;

  static constexpr std::size_t kMaxCommands=8;
  struct RecoveredTradeV1 {
    runtime::EventEnvelopeV1 owner_event{};
    execution::TradeReportV1 report{};
    std::uint64_t expected_venue_session_id{};
    std::optional<Grc2RoutePermitV1> permit;
  };
  runtime::InMemoryPartitionExecutorV1& executor_;
  Grc2CommitGateV1& gate_;
  AsyncPartitionStorageOwnerV1& storage_;
  gateway_sim::AsyncSimulatedGatewayV1& gateway_;
  AppliedIngressProjectionV1& projection_;
  execution::IngressStreamV1 stream_;
  std::optional<runtime::EventEnvelopeV1> initial_source_event_;
  std::array<CausalSimulationCommandV1,kMaxCommands> commands_{};
  std::size_t command_count_{};
  std::array<CausalSimulationCorrectionV1,kMaxCommands> corrections_{};
  std::size_t correction_count_{};
  std::array<RecoveredTradeV1,kMaxCommands> recovered_trades_{};
  std::size_t recovered_trade_count_{};
  bool valid_{};
  runtime::InProcessMessageBusV1 trade_bus_;
  runtime::InMemoryPartitionEventLoopV1 loop_;
  Phase phase_;
  const CausalSimulationCommandV1* active_{};
  const CausalSimulationCorrectionV1* active_correction_{};
  const RecoveredTradeV1* active_recovered_trade_{};
  std::optional<Grc2RoutePermitV1> permit_;
  std::optional<ResolvedIngressEventV1> resolved_;
  std::uint64_t resolved_authority_generation_{1};
  CausalSimulationCompletionV1 current_{};
  std::optional<CausalSimulationCompletionV1> last_completion_;
  std::size_t completed_commands_{};
  CausalExecutionHostCallbacksV1 hosted_{};

  [[nodiscard]] const CausalSimulationCommandV1* find(
      const runtime::EventEnvelopeV1& event) const noexcept;
  [[nodiscard]] const CausalSimulationCorrectionV1* find_correction(
      const runtime::EventEnvelopeV1& event) const noexcept;
  [[nodiscard]] const RecoveredTradeV1* find_recovered_trade(
      const runtime::EventEnvelopeV1& event) const noexcept;
  static runtime::PartitionPrepareStatusV2 prepare(
      void* context,const runtime::EventEnvelopeV1& event) noexcept;
  static void commit(void* context,const runtime::EventEnvelopeV1&) noexcept;
  static runtime::CompletionPollStatusV1 advance(void* context) noexcept;
  static runtime::CompletionPollStatusV1 collect_storage(void* context) noexcept;
  static bool drained(void* context) noexcept;
  [[nodiscard]] runtime::CompletionPollStatusV1 submitted(
      PartitionStorageSubmitStatusV1 status,Phase next) noexcept;
  [[nodiscard]] runtime::CompletionPollStatusV1 advance() noexcept;
  [[nodiscard]] runtime::CompletionPollStatusV1 collect_storage() noexcept;
  [[nodiscard]] runtime::CompletionPollStatusV1 take_gateway() noexcept;
  [[nodiscard]] bool prepare_hosted() noexcept;
  void finish() noexcept;

public:
  OwnerCausalExecutionLoopV1(runtime::InMemoryPartitionExecutorV1& executor,
      Grc2CommitGateV1& gate,AsyncPartitionStorageOwnerV1& storage,
      gateway_sim::AsyncSimulatedGatewayV1& gateway,
      AppliedIngressProjectionV1& projection,
      std::optional<runtime::EventEnvelopeV1> initial_source_event,
      std::span<const CausalSimulationCommandV1> commands,
      std::span<const CausalSimulationCorrectionV1> corrections={});
  [[nodiscard]] bool bind_owner() noexcept;
  // Bind the execution owner and its dependencies before borrowing its loop.
  [[nodiscard]] runtime::PartitionSchedulerStatusV1 register_with(
      runtime::InMemoryPartitionSchedulerV1& scheduler) noexcept;
  // One registration per adapter. Worker lifetime belongs to the host once
  // preparation is called. Publish
  // the command producer only after the host reaches Running.
  [[nodiscard]] runtime::TradingApplicationStatusV1 register_with(
      runtime::TradingApplicationHostV1& host,
      CausalExecutionHostCallbacksV1 callbacks) noexcept;
  [[nodiscard]] runtime::PartitionSubmitStatusV1 try_submit(
      const runtime::EventEnvelopeV1& event) noexcept;
  // Stage an explicit durable report for a route reconstructed by recovery.
  // Call from the host startup callback after recovery and before producers run.
  [[nodiscard]] bool accept_recovered_trade(
      const runtime::EventEnvelopeV1& owner_event,
      const execution::TradeReportV1& report,
      const Grc2RoutePermitV1& permit) noexcept;
  // Keep ticking through Stopped before joining borrowed workers.
  [[nodiscard]] bool request_stop() noexcept { return loop_.request_stop(); }
  [[nodiscard]] runtime::EventLoopTickResultV1 tick() noexcept {
    if (!valid_)
      return {runtime::EventLoopTickStatusV1::InvalidConfig,
              runtime::PartitionDrainStatusV1::Empty,0};
    return loop_.tick();
  }
  // Owner-thread observations. Completion covers projected fills, recorded
  // Risk/OMS rejections and command replay without another route attempt.
  [[nodiscard]] const auto& last_completion() const noexcept {
    return last_completion_;
  }
  // Owner-thread observation during a slow drain. No durable outcome is implied.
  [[nodiscard]] CausalSimulationStageV1 current_stage() const noexcept { return phase_; }
  // After a fault, identifies the interrupted owner step for the active
  // command or initial source event. The stage describes owner progress.
  // Recovery determines the durable outcome.
  [[nodiscard]] std::optional<CausalSimulationUnresolvedV1>
      unresolved_current() const noexcept;
  [[nodiscard]] std::size_t completed_commands() const noexcept {
    return completed_commands_;
  }
};

} // namespace gtrader::execution_projection

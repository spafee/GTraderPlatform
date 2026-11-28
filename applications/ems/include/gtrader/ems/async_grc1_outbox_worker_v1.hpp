#pragma once

#include <gtrader/ems/durable_grc1_route_outbox_v1.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace gtrader::ems {

enum class AsyncOutboxStartStatusV1 : std::uint8_t {
  Ready,InvalidConfig,Unavailable,AlreadyStarted,Stopped,ThreadError
};
enum class AsyncOutboxSubmitStatusV1 : std::uint8_t {
  Accepted,Backpressure,InvalidPlan,InvalidEvidence,WrongThread,NotReady
};
struct AsyncOutboxCompletionV1 {
  std::uint64_t plan_id{};
  Gro2ReadyStatusV1 ready{Gro2ReadyStatusV1::Unavailable};
  Gro2ClaimStatusV1 claim{Gro2ClaimStatusV1::Unavailable};
};
struct AsyncOutboxWorkerHooksV1 {
  std::atomic<bool>* pause_before_pop{};
  std::atomic<bool>* pause_before_publish{};
  std::atomic<bool>* entered_before_publish{};
  std::atomic<bool>* pause_before_gateway_publish{};
  std::atomic<bool>* entered_before_gateway_publish{};
  std::function<int(int)> sync;
};
// The journals have one owner after construction. No mutable alias is
// exposed to the owner while the Outbox worker validates their state.
class FrozenAsyncOutboxJournalsV1 {
  friend class AsyncGrc1OutboxWorkerV1;
  friend class AsyncOutboxEvidenceV1;
  market_reference::TrustedMarketReferenceCutV1 reference_;
  strategy_sim::DurableCandidateReceiptV1 candidate_;
  execution_flow::DurableSourceManifestV1 manifest_;
  std::unique_ptr<const strategy_sim::DurableQuoteDecisionV1> decisions_;
  std::unique_ptr<const execution_flow::DurableIngressSourceRegistry> registry_;
  std::unique_ptr<const execution_flow::OpenedIngressSourcesV1> sources_;
  [[nodiscard]] const auto& reference() const noexcept { return reference_; }
  [[nodiscard]] const auto& candidate() const noexcept { return candidate_; }
  [[nodiscard]] const auto& manifest() const noexcept { return manifest_; }
  [[nodiscard]] const auto& decisions() const noexcept { return *decisions_; }
  [[nodiscard]] const auto& registry() const noexcept { return *registry_; }
  // `const vector<unique_ptr<T>>&` is not deep const. Only the Outbox
  // worker may access this vector, and it passes it to read-only validators.
  [[nodiscard]] const auto& sources() const noexcept { return *sources_; }
public:
  FrozenAsyncOutboxJournalsV1(
      market_reference::TrustedMarketReferenceCutV1 reference,
      strategy_sim::DurableCandidateReceiptV1 candidate,
      execution_flow::DurableSourceManifestV1 manifest,
      std::unique_ptr<const strategy_sim::DurableQuoteDecisionV1> decisions,
      std::unique_ptr<const execution_flow::DurableIngressSourceRegistry>
          registry,
      std::unique_ptr<const execution_flow::OpenedIngressSourcesV1> sources)
      :reference_(std::move(reference)),candidate_(std::move(candidate)),
       manifest_(std::move(manifest)),decisions_(std::move(decisions)),
       registry_(std::move(registry)),sources_(std::move(sources)) {}
  FrozenAsyncOutboxJournalsV1(const FrozenAsyncOutboxJournalsV1&)=delete;
  FrozenAsyncOutboxJournalsV1& operator=(
      const FrozenAsyncOutboxJournalsV1&)=delete;
  FrozenAsyncOutboxJournalsV1(FrozenAsyncOutboxJournalsV1&&)=delete;
  FrozenAsyncOutboxJournalsV1& operator=(
      FrozenAsyncOutboxJournalsV1&&)=delete;
  [[nodiscard]] bool valid() const noexcept {
    return decisions_ && registry_ && sources_;
  }
};

class AsyncOutboxEvidenceV1 {
  std::shared_ptr<const FrozenAsyncOutboxJournalsV1> journals_;
  std::shared_ptr<const trading_sim::CommitGateV1> gate_;
  strategy_sim::DurableCandidateReceiptV1 candidate_;
public:
  AsyncOutboxEvidenceV1(
      std::shared_ptr<const FrozenAsyncOutboxJournalsV1> journals,
      std::shared_ptr<const trading_sim::CommitGateV1> gate)
      :journals_(std::move(journals)),gate_(std::move(gate)),
       candidate_(journals_ ? journals_->candidate() :
                  strategy_sim::DurableCandidateReceiptV1{}) {}
  AsyncOutboxEvidenceV1(
      std::shared_ptr<const FrozenAsyncOutboxJournalsV1> journals,
      std::shared_ptr<const trading_sim::CommitGateV1> gate,
      strategy_sim::DurableCandidateReceiptV1 candidate)
      :journals_(std::move(journals)),gate_(std::move(gate)),
       candidate_(std::move(candidate)) {}
  AsyncOutboxEvidenceV1(const AsyncOutboxEvidenceV1&)=delete;
  AsyncOutboxEvidenceV1& operator=(const AsyncOutboxEvidenceV1&)=delete;
  AsyncOutboxEvidenceV1(AsyncOutboxEvidenceV1&&)=delete;
  AsyncOutboxEvidenceV1& operator=(AsyncOutboxEvidenceV1&&)=delete;
  [[nodiscard]] bool valid() const noexcept {
    return journals_ && journals_->valid() && gate_ &&
        gate_->owns_dependencies();
  }
  [[nodiscard]] const auto& journals() const noexcept { return *journals_; }
  [[nodiscard]] const auto& gate() const noexcept { return *gate_; }
  [[nodiscard]] const auto& candidate() const noexcept { return candidate_; }
};

// Offline SPSC adapter. Evidence leases are preloaded on the control plane;
// the owner copies only a fixed-size credential and evidence index into a
// preallocated slot. All file calls occur on the worker.
// Transferred journal ownership prevents concurrent mutation through this
// API. An Accepted request has no durability proof until
// its completion arrives; a missing completion requires recovery inspection.
class AsyncGrc1OutboxWorkerV1 {
  struct Request {
    std::uint64_t plan_id{};
    std::variant<trading_sim::VerifiedRiskOmsCutV1,
                 trading_sim::ReplayedRiskOmsReceiptV1> credential;
    std::size_t evidence_index{};
    std::uint64_t expected_venue_session_id{};
  };
  std::filesystem::path gro2_path_,grc1_path_;
  GatewayClaimQueueV1& claims_;
  AsyncOutboxWorkerHooksV1 hooks_{};
  std::vector<std::shared_ptr<const AsyncOutboxEvidenceV1>> evidence_;
  std::vector<std::optional<Request>> requests_;
  std::vector<AsyncOutboxCompletionV1> completions_;
  std::vector<std::uint64_t> unresolved_;
  alignas(64) std::atomic<std::uint64_t> request_head_{};
  alignas(64) std::atomic<std::uint64_t> request_tail_{};
  alignas(64) std::atomic<std::uint64_t> completion_head_{};
  alignas(64) std::atomic<std::uint64_t> completion_tail_{};
  std::atomic<std::uint64_t> inflight_plan_id_{};
  // Bit 0 closes submission; bit 1 covers the one owner submission.
  std::atomic<std::uint32_t> submit_state_{};
  std::atomic<bool> stop_requested_{},startup_done_{},ready_{},faulted_{};
  std::thread worker_;
  std::thread::id owner_{};
  bool owner_bound_{},ever_started_{},valid_{};
  bool stop_joined_{};
  void run() noexcept;
  [[nodiscard]] AsyncOutboxSubmitStatusV1 enqueue(Request request) noexcept;
public:
  AsyncGrc1OutboxWorkerV1(std::filesystem::path gro2_path,
      std::filesystem::path grc1_path,GatewayClaimQueueV1& claims,
      std::size_t request_capacity,std::size_t completion_capacity,
      std::vector<std::shared_ptr<const AsyncOutboxEvidenceV1>> evidence,
      AsyncOutboxWorkerHooksV1 hooks={});
  ~AsyncGrc1OutboxWorkerV1();
  AsyncGrc1OutboxWorkerV1(const AsyncGrc1OutboxWorkerV1&)=delete;
  AsyncGrc1OutboxWorkerV1& operator=(
      const AsyncGrc1OutboxWorkerV1&)=delete;
  [[nodiscard]] AsyncOutboxStartStatusV1 start() noexcept;
  [[nodiscard]] bool bind_owner() noexcept;
  [[nodiscard]] AsyncOutboxSubmitStatusV1 submit_fresh(
      std::uint64_t plan_id,
      const trading_sim::VerifiedRiskOmsCutV1& cut,
      std::size_t evidence_index=0,
      std::uint64_t expected_venue_session_id=0) noexcept;
  [[nodiscard]] AsyncOutboxSubmitStatusV1 submit_recovered(
      std::uint64_t plan_id,
      const trading_sim::ReplayedRiskOmsReceiptV1& receipt,
      std::size_t evidence_index=0,
      std::uint64_t expected_venue_session_id=0) noexcept;
  [[nodiscard]] std::optional<AsyncOutboxCompletionV1> try_poll() noexcept;
  [[nodiscard]] bool faulted() const noexcept {
    return faulted_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool stopping() const noexcept {
    return (submit_state_.load(std::memory_order_acquire)&1U)!=0;
  }
  // After stop(), each ID here had Accepted without a completion. Inspect
  // GRO2 on recovery before any retry; its durable state may be Unknown.
  [[nodiscard]] std::span<const std::uint64_t> unresolved_plan_ids()
      const noexcept {
    return stop_joined_ ? std::span<const std::uint64_t>(unresolved_) :
                          std::span<const std::uint64_t>{};
  }
  void stop() noexcept;
};

} // namespace gtrader::ems

#pragma once

#include <gtrader/runtime/single_producer_admission_v1.hpp>
#include <gtrader/contracts/external_cancel_v1.hpp>

#include <gtrader/execution/ingress_journal.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <thread>
#include <vector>

namespace gtrader::execution {

enum class AsyncIngressStartStatusV1 : std::uint8_t {
  Ready,InvalidConfig,AlreadyStarted,ThreadError,WriterBusy,
  SourceMismatch,UnsupportedSource,CapacityExceeded,Unavailable,
  UnclassifiedRaw
};
enum class AsyncIngressSubmitStatusV1 : std::uint8_t {
  TransportAccepted,Backpressure,Invalid,WrongThread,NotReady
};
enum class AsyncIngressCompletionStatusV1 : std::uint8_t {
  BusinessApplied,ClassifiedNoEconomic,CancelConverged,Replay,Rejected,
  DurableUnapplied,Unavailable,RawDurableUnclassified
};
enum class EconomicAdmissionStatusV1 : std::uint8_t {
  Authorized, Rejected, Unavailable
};
struct AsyncIngressSourceCutV1 {
  IngressStreamV1 stream{};
  IngressFileIdentityV1 file{};
  IngressClassifiedPrefixCutV1 prefix{};
};
using AsyncIngressCancelVerifierV1=std::function<bool(
    const contracts::ExternalCancelConfirmedV1&,
    const AsyncIngressSourceCutV1&)>;
using AsyncIngressCancelVerifierFactoryV1=std::function<
    AsyncIngressCancelVerifierV1(ExecutionIngressJournal&)>;
struct AsyncIngressCompletionV1 {
  TradeReportV1 report{};
  bool economic{};
  std::optional<contracts::ExternalCancelConfirmedV1> cancel;
  AsyncIngressCompletionStatusV1 status{
      AsyncIngressCompletionStatusV1::Unavailable};
  IngressAppendResult result{};
  std::optional<AsyncIngressSourceCutV1> cut;
};
struct RecoveredIngressEventV1 {
  TradeReportV1 report{};
  bool economic{};
  std::optional<contracts::ExternalCancelConfirmedV1> cancel;
  std::optional<ExecutionCorrectionV2> correction{};
};
struct AsyncIngressWorkerHooksV1 {
  std::atomic<bool>* pause_before_pop{};
  std::atomic<bool>* pause_after_durable{};
  std::atomic<bool>* entered_after_durable{};
  std::function<int(int)> before_sync;
  // Runs on the worker, before any economic WAL or Fact Ledger write.
  // Strict callers provide admission for ordinary and V8-classified trades.
  // V9 recovery uses the separate witness verifier on this same worker.
  bool strict_economic_admission{};
  std::function<EconomicAdmissionStatusV1(const TradeReportV1&)>
      admit_economic;
  IngressReconciliationVerifierV1 verify_reconciliation;
  // Runs on the Ingress worker after the cancel prefix is durable and again
  // belongs beside the resolver's durable Risk/OMS authority verification.
  AsyncIngressCancelVerifierV1 verify_cancel_convergence;
  // Supplies the exact, durable Ingress/Risk/OMS verifier only on the
  // storage worker. It must be stable for the lifetime of the worker.
  AsyncIngressCancelVerifierV1 verify_recovered_cancel;
  // Called on the worker after it opens the exact Ingress Journal. The
  // returned verifier lives and is destroyed on that worker, so durable Risk
  // and OMS objects can share the Journal's single-writer lifecycle.
  AsyncIngressCancelVerifierFactoryV1 make_cancel_verifier;
};

// One source writer on a background thread. TransportAccepted only transfers
// a value into the bounded ring; only a classified completion may be given
// to the owner projection. No Journal reference crosses this boundary.
class AsyncIngressWorkerV1 {
  struct Request {
    TradeReportV1 report{};
    bool economic{};
    std::optional<contracts::ExternalCancelConfirmedV1> cancel;
  };
  std::filesystem::path path_;
  IngressStreamV1 stream_{};
  IngressFileIdentityV1 expected_file_{};
  AsyncIngressWorkerHooksV1 hooks_{};
  std::vector<std::optional<Request>> requests_;
  std::vector<AsyncIngressCompletionV1> completions_;
  std::vector<RecoveredIngressEventV1> recovered_;
  std::optional<AsyncIngressSourceCutV1> recovered_cut_;
  std::optional<TradeReportV1> recovered_unclassified_;
  std::vector<std::uint64_t> unresolved_;
  alignas(64) std::atomic<std::uint64_t> request_head_{};
  alignas(64) std::atomic<std::uint64_t> request_tail_{};
  alignas(64) std::atomic<std::uint64_t> completion_head_{};
  alignas(64) std::atomic<std::uint64_t> completion_tail_{};
  std::atomic<std::uint64_t> inflight_event_id_{};
  runtime::SingleProducerAdmissionV1 submission_;
  std::atomic<bool> stop_requested_{},startup_done_{},ready_{},faulted_{};
  std::atomic<AsyncIngressStartStatusV1> start_status_{
      AsyncIngressStartStatusV1::Unavailable};
  std::thread worker_;
  std::thread::id owner_{};
  bool owner_bound_{},ever_started_{},valid_{},stop_joined_{};
  void run() noexcept;
  [[nodiscard]] AsyncIngressSubmitStatusV1 enqueue(Request request) noexcept;
public:
  AsyncIngressWorkerV1(std::filesystem::path path,IngressStreamV1 stream,
      IngressFileIdentityV1 expected_file,std::size_t request_capacity,
      std::size_t completion_capacity,std::size_t recovery_capacity,
      AsyncIngressWorkerHooksV1 hooks={});
  ~AsyncIngressWorkerV1();
  AsyncIngressWorkerV1(const AsyncIngressWorkerV1&)=delete;
  AsyncIngressWorkerV1& operator=(const AsyncIngressWorkerV1&)=delete;
  [[nodiscard]] AsyncIngressStartStatusV1 start() noexcept;
  [[nodiscard]] bool bind_owner() noexcept;
  [[nodiscard]] AsyncIngressSubmitStatusV1 try_submit_trade(
      const TradeReportV1& report) noexcept;
  [[nodiscard]] AsyncIngressSubmitStatusV1 try_submit_non_economic(
      const runtime::EventEnvelopeV1& envelope) noexcept;
  [[nodiscard]] AsyncIngressSubmitStatusV1 try_submit_cancel(
      const contracts::ExternalCancelConfirmedV1& fact) noexcept;
  [[nodiscard]] std::optional<AsyncIngressCompletionV1> try_poll() noexcept;
  [[nodiscard]] std::size_t pending_completions() const noexcept;
  [[nodiscard]] std::span<const RecoveredIngressEventV1> recovered()
      const noexcept;
  [[nodiscard]] std::optional<AsyncIngressSourceCutV1> recovered_cut()
      const noexcept;
  [[nodiscard]] std::optional<TradeReportV1> recovered_unclassified_raw()
      const noexcept {
    return startup_done_.load(std::memory_order_acquire) ?
        recovered_unclassified_ : std::nullopt;
  }
  // After stop, IDs accepted but not observed by owner polling, including
  // completions still in the ring. Reconcile these against the WAL on restart.
  [[nodiscard]] std::span<const std::uint64_t> unresolved_event_ids()
      const noexcept;
  [[nodiscard]] bool faulted() const noexcept {
    return faulted_.load(std::memory_order_acquire);
  }
  void stop() noexcept;
};

} // namespace gtrader::execution

#pragma once

#include <gtrader/execution_projection/window_guard_v1.hpp>

#include <gtrader/ems/route_plan_v1.hpp>
#include <gtrader/execution_projection/protected_backlog_v1.hpp>
#include <gtrader/execution_projection/simulated_counter_v1.hpp>
#include <gtrader/execution/ingress_stream_v1.hpp>
#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>
#include <gtrader/runtime/event_envelope.hpp>
#include <gtrader/runtime/fixed_index_v1.hpp>
#include <gtrader/strategy_sim/in_memory_quote_evaluator_v1.hpp>
#include <gtrader/trading_sim/preallocated_risk_oms_v1.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <thread>
#include <vector>

namespace gtrader::execution_projection {

class CounterStrategyDirectoryV1;
class CounterParentAllocationV1;
struct CounterStrategyInputV1;

enum class InMemoryExecutionStatusV1 : std::uint8_t {
  MemoryApplied,NoSignal,Replay,Backpressure,SlotsExhausted,WrongThread,Faulted,RiskRejected,
  HandedOff,ReportApplied,ReportBuffered,CancelRequested,ReconcileRequired,SidecarFault,Unavailable,
  QuoteCapacity,QuoteSkipped,SidecarStopped
};

// Value-only report state at an owner turn. A cancel request remains
// distinguishable from a confirmed cancellation and from a rejected order.
struct MemoryOrderProgressV1 {
  std::uint64_t filled{},cancel_request_id{};
  bool accepted{},cancelled{},rejected{};
  bool operator==(const MemoryOrderProgressV1&) const=default;
};

enum class MemoryRecoveryV1 : std::uint8_t {
  Ready,Unavailable,Incomplete,ScopeMismatch,PrefixConflict,StateMismatch,Capacity,Claimed
};

// Supplying this policy selects asynchronous reports and closed startup.
// One order has one reservation and one optional emergency cancel.
struct MemoryProtectionV1 {
  std::uint32_t trading_day{};
  std::size_t high_water{},low_water{};
  // Zero is reserved for legacy simulations without account-query recovery.
  std::uint64_t config_version{};
  // Cold resource budget for this owner. Omit to preallocate the original
  // full range. A smaller value requires a verified handoff before reuse.
  std::optional<std::size_t> quote_capacity{};
  // Historical storage control only. On pressure consume valid observations
  // without sending a command or retrying the decision after the queue drains.
  bool consume_throttled_quotes{};
  // Cold gateway handoff only. Reserve a historical prefix in addition to
  // the live slot budget. Rebuild all old identities before opening admission.
  std::size_t retained_slots{};
  // Offline comparison with the original storage-gated contract only.
  // Normal sessions reserve the complete generation before admission.
  bool storage_control{};
  // Offline private receiver only. Ordinary cancel confirmations never
  // imply finality. Enable only for a counter that seals residuals.
  bool terminal_cancels{};
  [[nodiscard]] MemoryProtectionV1 as_storage_control() const noexcept {
    auto result=*this;
    result.storage_control=true;
    return result;
  }
};

// Preassigned identifiers only. The next strategy candidate consumes one
// slot. Its intent, quantity and price are determined from the incoming quote.
// Only the synchronous comparison uses the four preassigned Risk/OMS and
// fill/execution IDs. Protected sessions require the other five fields.
struct InMemoryExecutionSlotV1 {
  std::uint64_t event_id{},risk_command_id{},oms_command_id{},order_id{},
      order_revision{},reservation_id{},plan_id{},fill_event_id{},execution_id{};
};

// Opt-in simulated numbering for a static, contiguous slot layout. The
// independent issuer reserves the entire interval before trading starts.
// All generated references are exactly 12 decimal digits. No truncation.
struct CounterReferenceRangeV1 {
  using Word=std::uint64_t;
  MemoryScopeV1 scope;
  Word config_version{},first_ref{},slots{},max_quote{};
  Word first_event{},first_order{},revision{},first_reservation{},first_plan{};
  Word strategy_count{1};
  // STR2 requires one complete, ordered submission stream. Only a handed-off
  // order consumes an internal slot. Local denials retain distinct receipts.
  bool dense{};
  bool pooled{};  // An independent parent plan is mandatory for this interval.
  [[nodiscard]] Word stride() const noexcept { return dense ? 1 : slots; }
  bool operator==(const CounterReferenceRangeV1&) const=default;
  // Check the complete installed layout once, before enabling the range.
  [[nodiscard]] bool matches(const MemoryScopeV1&,Word version,Word max_sequence,
      std::span<const InMemoryExecutionSlotV1>) const noexcept;
  // The external request adapter computes the number entirely in memory.
  [[nodiscard]] std::optional<Word> reference(const MemoryRouteFactV1&) const noexcept;
private:
  friend class CounterStrategyDirectoryV1;
  [[nodiscard]] std::optional<Word> encode(const MemoryRouteFactV1&,Word lane) const noexcept;
};

// Volatile comparison data only. Business describes the admission before
// the synthetic fill. Position, reserved and executed lots follow the fill.
struct InMemoryExecutionResultV1 {
  std::uint64_t command_sequence{},source_sequence{},event_id{},plan_id{};
  trading_sim::RiskOmsResultV1 business{};
  execution::TradeReportV1 fill{};
  std::int64_t position_lots{};
  std::uint64_t reserved_lots{},executed_lots{};
  strategy_sim::NormalizedTopOfBookV1 quote{};
  std::uint64_t evaluation_time_ns{};
  ems::RoutePlanV1 plan{};
  trading_sim::RiskOmsCommandV1 command{};
};

// Offline simulation with one quote owner and one result consumer. The
// constructor preallocates strategy history, Risk/OMS and the result queue.
// No result is a durable acknowledgement, recovery cut or external send permit.
class InMemoryExecutionV1 {
  const std::thread::id owner_{std::this_thread::get_id()};
  const risk::QuantityRiskScopeV1 scope_;
  const execution::IngressStreamV1 stream_;
  const std::uint64_t venue_session_id_;
  std::vector<InMemoryExecutionSlotV1> slots_;
  strategy_sim::InMemoryQuoteEvaluatorV1 evaluator_;
  trading_sim::PreallocatedRiskOmsV1 state_;
  runtime::BoundedSpscQueueV1<InMemoryExecutionResultV1> results_;
  struct Session {
    const std::uint64_t identity;
    MemoryScopeV1 scope;
    strategy_sim::StrategyIntentConfigV1 strategy;
    std::uint64_t maximum{},initial_event{},quote_barrier{},quote_base{};
    // Owner only. Includes attempts blocked before quote consumption.
    std::uint64_t evaluation_floor{};
    // One immutable submit or applied report per delivery. A cancel only
    // adds its request ID to the original submit. No caller-owned addresses.
    struct Delivery {
      const MemoryRouteFactV1* source;
      std::uint64_t cancel{},delivery_sequence{};
      Delivery(const MemoryRouteFactV1& fact,std::uint64_t id=0) noexcept
          :source(&fact),cancel(id) {}
      Delivery(MemoryRouteFactV1&&,std::uint64_t=0)=delete;
    };
    ProtectedBacklogV1<Delivery> backlog;
    // Non-indexed cold replay publishes references into the fenced source.
    std::shared_ptr<const std::vector<MemoryRouteFactV1>> recovery_source;
    struct Route {
      CounterOrderV1 order{};
      bool final{};
      [[nodiscard]] std::size_t credits() const noexcept;
    };
    // A cold handoff may retain this allocation after either endpoint exits.
    // Only submit and cancel identity are inspected after outbound retirement.
    std::shared_ptr<std::vector<Route>> routes;
    std::vector<MemoryRouteFactV1> reports;
    // Plans and all prospective submit event IDs are seeded at startup.
    // Receipts and cancellations are indexed only after admission.
    runtime::FixedIndexV1<1> plan_slots,command_events,report_events,executions;
    const std::uint64_t config_version;
    const bool consume_throttled_quotes,terminal_cancels;
    const std::size_t retained_slots;
    std::optional<std::size_t> funded_submissions;
    // Cumulative daily authority. Even a cancellation cannot replenish it.
    std::uint64_t daily_grant{UINT64_MAX};
    std::shared_ptr<std::atomic<bool>> carry_block;
    std::shared_ptr<WindowGuardV1> remote_guard;
    std::size_t report_count{};
    std::atomic<bool> running{};
    bool isolated{},fresh{},dense{},query_only{},undersized_order{},restore_from_gateway{};
    std::shared_ptr<MemoryGatewayV1> gateway;
    // The verified prefix is immutable even if the original receiver exits.
    // A gateway uses implicit delivery numbers. Otherwise retain only the
    // verified local records with their original delivery numbers.
    std::shared_ptr<const std::vector<MemoryRouteFactV1>> prefix;
    std::size_t prefix_size{};
    std::optional<MemoryRouteFactV1> first_anomaly;
    Session(MemoryScopeV1 scope,strategy_sim::StrategyIntentConfigV1 strategy,
            std::uint64_t maximum,std::uint64_t initial_event,
            std::size_t slots,std::size_t capacity,MemoryProtectionV1 policy);
    [[nodiscard]] std::optional<std::size_t> route_index(std::uint64_t plan) const noexcept;
    [[nodiscard]] Route* find(std::uint64_t plan) noexcept;
  };
  std::optional<Session> session_;
  [[nodiscard]] InMemoryExecutionStatusV1 decide(
      const strategy_sim::NormalizedTopOfBookV1&,std::uint64_t,MemoryRouteFactV1*,
      bool child_allowed=true) noexcept;
  [[nodiscard]] InMemoryExecutionStatusV1 cancel(
      std::uint64_t plan,std::uint64_t id,MemoryRouteFactV1&,
      const MemoryRouteFactV1*& original) noexcept;
  [[nodiscard]] InMemoryExecutionStatusV1 offer(
      const strategy_sim::NormalizedTopOfBookV1* quote,std::uint64_t now_or_plan,
      std::uint64_t request_id,MemoryRouteFactV1&,const CounterStrategyInputV1* =nullptr) noexcept;
  [[nodiscard]] bool apply_report(Session::Route&,const MemoryRouteFactV1&) noexcept;
  [[nodiscard]] bool replay_submit(const MemoryRouteFactV1&) noexcept;
  [[nodiscard]] bool reconcile_terminal(Session::Route&) noexcept;
  [[nodiscard]] bool close_rejected_cancel(const MemoryRouteFactV1& submit,
                                            std::uint64_t request) noexcept;
  std::size_t next_slot_{};  // Legacy numbering also retires denied candidate slots.
  std::atomic<std::size_t> completed_{};
  std::atomic<bool> healthy_{};

public:
  InMemoryExecutionV1(risk::QuantityRiskScopeV1 scope,std::uint64_t max_lots,
      execution::IngressStreamV1 stream,std::uint64_t venue_session_id,
      runtime::EventEnvelopeV1 initial_source,std::span<const oms::Order> orders,
      std::span<const InMemoryExecutionSlotV1> slots,std::size_t queue_capacity,
      strategy_sim::StrategyIntentConfigV1 strategy,contracts::MarketReferenceV1 reference,
      std::optional<MemoryProtectionV1> protection={});

  ~InMemoryExecutionV1();
  [[nodiscard]] bool healthy() const noexcept { return healthy_.load(std::memory_order_acquire); }
  // Count successful simulated fills only. Rejections never advance the fill stream.
  [[nodiscard]] std::size_t completed_commands() const noexcept {
    return session_ && !session_->running ? 0 : completed_.load(std::memory_order_acquire);
  }
  // All unconfirmed facts, including the immutable recovery suffix. May
  // exceed the live queue capacity. Use queued() to compute physical room.
  [[nodiscard]] std::size_t pending() const noexcept {
    if (!session_) return results_.pending();
    return session_->running ? session_->backlog.pending() : 0;
  }
  [[nodiscard]] std::size_t queued() const noexcept {
    if (!session_) return results_.pending();
    return session_->running ? session_->backlog.queue_.pending() : 0;
  }
  // Replay slots still usable in this generation, bounded by the remaining
  // global quote range. Does not grant permission to send or resume.
  [[nodiscard]] std::optional<std::uint64_t> remaining_quote_capacity() const noexcept;
  // Physical unconsumed identifiers only. A positive count grants neither
  // funds, quote capacity, gateway ownership nor admission through backpressure.
  [[nodiscard]] std::optional<std::size_t> remaining_order_slots() const noexcept {
    if (!on_owner_thread() || !healthy() || !session_ || !session_->running) return {};
    return slots_.size()-next_slot_;
  }
  // Only the constructing thread may evaluate quotes. Backpressure leaves
  // the new quote unseen, so a retry must pass the current evaluation time.
  [[nodiscard]] InMemoryExecutionStatusV1 try_quote(
      const strategy_sim::NormalizedTopOfBookV1& quote,
      std::uint64_t evaluation_time_ns) noexcept;

  [[nodiscard]] bool on_owner_thread() const noexcept {
    return owner_==std::this_thread::get_id();
  }
  [[nodiscard]] std::optional<MemoryScopeV1> protected_scope() const noexcept {
    if (!session_) return {};
    return session_->scope;
  }
  // Fresh simulation only. A nonempty account must use the cold storage adapter.
  [[nodiscard]] MemoryRecoveryV1 start_empty(SimulatedCounterV1& counter,
      std::uint64_t quote_barrier_ns) noexcept {
    if (!counter.fenced() || !counter.facts().empty()) return MemoryRecoveryV1::Incomplete;
    const auto result=recover(counter,{},quote_barrier_ns,0);
    if (result==MemoryRecoveryV1::Ready) session_->fresh=true;
    return result;
  }
private:
  friend class AsyncMemoryWriterV1;
  friend class MemorySidecarV1;
  friend class OfflineMirrorProbeV1;
  friend class GenerationIssuerV1;
  [[nodiscard]] bool reserve_carry_reopen(SimulatedCounterV1&) noexcept;
  void release_carry_reopen(bool enabled) noexcept;
  friend struct MemoryGatewayV1;
  friend class CounterRecoveryV1;
  friend class CounterSendFenceV1;
  [[nodiscard]] MemoryReceiverPermitV1 connect_gateway(
      SimulatedCounterV1& venue,bool claimed,
      std::shared_ptr<const CounterStrategyDirectoryV1>,std::vector<std::uint64_t> references={},
      std::shared_ptr<const CounterParentAllocationV1> parents={});
  [[nodiscard]] std::uint64_t session_id() const noexcept {
    return session_ ? session_->identity : 0;
  }
  [[nodiscard]] bool matches_prefix(std::span<const MemoryRouteFactV1> prefix) const noexcept;
  // Cold only. Inputs come from an independently fenced simulated counter
  // and the verified local sidecar prefix. No recovered request is sent.
  [[nodiscard]] MemoryRecoveryV1 recover(SimulatedCounterV1& counter,
      std::shared_ptr<const std::vector<MemoryRouteFactV1>> verified,std::uint64_t quote_barrier_ns,
      std::uint64_t last_quote_sequence) noexcept;
public:
  // Release only the terminal residual sealed by the bound receiver.
  // False leaves risk unchanged (including a repeat or missing evidence).
  [[nodiscard]] bool release_sealed_cancel(std::uint64_t plan) noexcept;
  // Cold, exclusive binding of an unused owner and a distinct empty venue.
  // Once bound, commands are published automatically. Output is observational.
  [[nodiscard]] MemoryReceiverPermitV1 bind_gateway(SimulatedCounterV1& venue,
      std::shared_ptr<const CounterStrategyDirectoryV1> directory={},
      std::shared_ptr<const CounterParentAllocationV1> parents={});
  // Clean stop only. A successful stop permanently closes new commands.
  [[nodiscard]] bool retire_gateway() noexcept;
  // Protected sessions return only fresh requests. On a non-success result
  // the caller's output is cleared, including replay and capacity refusal.
  // Only the historical comparison can skip a quote. Backpressure leaves
  // it unseen, e.g. while waiting for an outstanding report to be applied.
  [[nodiscard]] InMemoryExecutionStatusV1 try_route(
      const strategy_sim::NormalizedTopOfBookV1&,std::uint64_t,MemoryRouteFactV1& request) noexcept;
  // Required for a directory-bound session. Freeze the original reference
  // before handing the request to the consumer.
  [[nodiscard]] InMemoryExecutionStatusV1 try_route(
      const strategy_sim::NormalizedTopOfBookV1&,std::uint64_t,MemoryRouteFactV1& request,
      const CounterStrategyInputV1&) noexcept;
  [[nodiscard]] InMemoryExecutionStatusV1 try_cancel(
      std::uint64_t plan,std::uint64_t request_id,MemoryRouteFactV1& request) noexcept;
  [[nodiscard]] InMemoryExecutionStatusV1 try_report(
      const MemoryScopeV1&,const MemoryRouteFactV1&) noexcept;
  // Apply at most one already published receiver fact in source order.
  // Unavailable means there is no next report or no active gateway.
  [[nodiscard]] InMemoryExecutionStatusV1 try_apply_gateway_report() noexcept;
  // One deferred report per call, preserving a bounded owner turn.
  [[nodiscard]] InMemoryExecutionStatusV1 try_apply_buffered() noexcept;
  // A missing plan, unavailable session or foreign thread has no observation.
  [[nodiscard]] std::optional<MemoryOrderProgressV1> order_progress(
      std::uint64_t plan) const noexcept;
  [[nodiscard]] std::optional<std::int64_t> position_lots() const noexcept;
  [[nodiscard]] std::optional<std::uint64_t> reserved_lots() const noexcept;
  [[nodiscard]] std::size_t protected_slots() const noexcept {
    return session_ && session_->running ? session_->backlog.credits() : 0;
  }
  // Storage diagnostics never gate a normal session.
  [[nodiscard]] std::size_t storage_capacity() const noexcept {
    return session_ ? session_->backlog.capacity_ : 0;
  }
  [[nodiscard]] bool sidecar_failed() const noexcept {
    return session_ && session_->backlog.failed();
  }
  // The bound writer closed without a storage error. Its claim cannot
  // transfer to a new file or worker within this session.
  [[nodiscard]] bool sidecar_stopped() const noexcept {
    return session_ && session_->backlog.writer()==ProtectedBacklogV1<Session::Delivery>::Writer::Stopped;
  }
  [[nodiscard]] bool throttled() const noexcept {
    return session_ && session_->running && session_->backlog.throttled();
  }
  [[nodiscard]] std::uint64_t delivered() const noexcept {
    return session_ && session_->running ? session_->backlog.delivered() : 0;
  }
  // The first anomaly is diagnostic only. The source retains ownership of
  // every rejected report until successful replay or full reconciliation.
  [[nodiscard]] std::optional<MemoryRouteFactV1> first_anomaly() const noexcept {
    if (!on_owner_thread() || !session_) return {};
    return session_->first_anomaly;
  }
private:
  [[nodiscard]] bool bind_sidecar() noexcept {
    return session_ && session_->running && !on_owner_thread() &&
           session_->backlog.bind_consumer();
  }
  [[nodiscard]] const MemoryRouteFactV1* sidecar_front(
      std::size_t offset,MemoryRouteFactV1& recovered) noexcept;
  [[nodiscard]] bool acknowledge(std::uint64_t sequence) noexcept {
    return session_ && session_->backlog.acknowledge(sequence);
  }
  [[nodiscard]] bool fail_delivery(std::uint64_t sequence) noexcept {
    return session_ && session_->backlog.fail(sequence);
  }
public:
  [[nodiscard]] bool bind_consumer() noexcept {
    if (session_) return false;
    return (healthy() || pending()) && results_.bind_consumer()==runtime::QueueStatusV1::Ok;
  }
  // A consumer may retain the front item until its downstream work succeeds.
  // The pointer expires on successful discard_front() or try_poll().
  [[nodiscard]] const InMemoryExecutionResultV1* front() noexcept {
    return results_.front().value;
  }
  [[nodiscard]] bool discard_front() noexcept {
    return results_.discard_front()==runtime::QueueStatusV1::Ok;
  }
  [[nodiscard]] std::optional<InMemoryExecutionResultV1> try_poll() noexcept {
    return results_.try_take().value;
  }
};

} // namespace gtrader::execution_projection

#pragma once

#include <gtrader/ems/route_plan_v1.hpp>
#include <gtrader/execution/ingress_stream_v1.hpp>
#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>
#include <gtrader/runtime/event_envelope.hpp>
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

enum class InMemoryExecutionStatusV1 : std::uint8_t {
  MemoryApplied,NoSignal,Replay,Backpressure,SlotsExhausted,WrongThread,Faulted,RiskRejected
};

// Preassigned identifiers only. The next strategy candidate consumes one
// slot. Its intent, quantity and price are determined from the incoming quote.
struct InMemoryExecutionSlotV1 {
  std::uint64_t event_id{},risk_command_id{},oms_command_id{},order_id{},
      order_revision{},reservation_id{},plan_id{},fill_event_id{},execution_id{};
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
  std::size_t next_slot_{};  // Producer only. A risk rejection also consumes its IDs.
  std::atomic<std::size_t> completed_{};
  std::atomic<bool> healthy_{};

public:
  InMemoryExecutionV1(risk::QuantityRiskScopeV1 scope,std::uint64_t max_lots,
      execution::IngressStreamV1 stream,std::uint64_t venue_session_id,
      runtime::EventEnvelopeV1 initial_source,std::span<const oms::Order> orders,
      std::span<const InMemoryExecutionSlotV1> slots,std::size_t queue_capacity,
      strategy_sim::StrategyIntentConfigV1 strategy,contracts::MarketReferenceV1 reference);

  [[nodiscard]] bool healthy() const noexcept { return healthy_.load(std::memory_order_acquire); }
  // Count successful simulated fills only. Rejections never advance the fill stream.
  [[nodiscard]] std::size_t completed_commands() const noexcept {
    return completed_.load(std::memory_order_acquire);
  }
  [[nodiscard]] std::size_t pending() const noexcept { return results_.pending(); }
  // Only the constructing thread may evaluate quotes. Backpressure leaves
  // the new quote unseen, so a retry must pass the current evaluation time.
  [[nodiscard]] InMemoryExecutionStatusV1 try_quote(
      const strategy_sim::NormalizedTopOfBookV1& quote,
      std::uint64_t evaluation_time_ns) noexcept;

  [[nodiscard]] bool bind_consumer() noexcept {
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

#pragma once

#include <gtrader/execution_projection/memory_route_fact_v1.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace gtrader::execution_projection {

// Independently supplied account totals at the same simulated cut. An empty
// account still has the non-economic initial source event at sequence one.
struct CounterCoverageV1 {
  std::size_t orders{},facts{};
  std::uint64_t last_source{1};
  std::int64_t position{};
  std::uint64_t reserved{};
  bool operator==(const CounterCoverageV1&) const =default;
};

struct CounterOrderV1 {
  MemoryRouteFactV1 submit{};
  std::uint64_t filled{},cancel_request_id{};
  bool accepted{},cancelled{},rejected{};
};

// A single simulated venue session, kept alive across trading-owner replacement.
// Before fencing, only the serialized venue writer may inspect the spans.
// Once fenced, all entries are immutable for the lifetime of this counter.
class SimulatedCounterV1 {
  enum class State : std::uint8_t { Invalid,Open,Busy,Fenced,Claimed,Disputed };
  static_assert(std::atomic<State>::is_always_lock_free);
  std::atomic<State> state_{State::Invalid};
  const MemoryScopeV1 scope_;
  const std::uint64_t max_lots_;
  std::vector<CounterOrderV1> orders_;
  std::vector<MemoryRouteFactV1> facts_;
  std::size_t order_count_{},fact_count_{};
  std::uint64_t last_source_{1},reserved_{};
  std::int64_t position_{};

  friend class InMemoryExecutionV1;
  void dispute() noexcept {
    auto expected=State::Fenced;
    (void)state_.compare_exchange_strong(expected,State::Disputed);
  }
  [[nodiscard]] bool disputed() const noexcept { return state_.load()==State::Disputed; }
  [[nodiscard]] bool append(const MemoryRouteFactV1& fact) noexcept;
  [[nodiscard]] bool apply_report(CounterOrderV1& order,
                                  const MemoryRouteFactV1& fact) noexcept;
public:
  SimulatedCounterV1(MemoryScopeV1 scope,std::uint64_t max_lots,
                     std::size_t max_orders,std::size_t max_facts);
  // Input has no sidecar delivery sequence. An exact repeat is idempotent.
  [[nodiscard]] bool record(const MemoryScopeV1& source,const MemoryRouteFactV1& fact) noexcept;
  [[nodiscard]] bool fence_and_close(CounterCoverageV1 expected) noexcept;
  [[nodiscard]] bool fenced() const noexcept;
  [[nodiscard]] bool claim_recovery() noexcept;
  [[nodiscard]] const MemoryScopeV1& scope() const noexcept { return scope_; }
  [[nodiscard]] std::span<const CounterOrderV1> orders() const noexcept {
    return {orders_.data(),order_count_};
  }
  [[nodiscard]] std::span<const MemoryRouteFactV1> facts() const noexcept {
    return {facts_.data(),fact_count_};
  }
  [[nodiscard]] std::uint64_t max_lots() const noexcept { return max_lots_; }
  [[nodiscard]] std::int64_t position_lots() const noexcept { return position_; }
  // Only working orders count here. Until finality the owner also retains
  // cancelled residuals against possible late executions.
  [[nodiscard]] std::uint64_t reserved_lots() const noexcept { return reserved_; }
};

} // namespace gtrader::execution_projection

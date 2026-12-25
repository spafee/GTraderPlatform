#pragma once

#include <gtrader/execution_projection/memory_route_fact_v1.hpp>
#include <gtrader/runtime/fixed_index_v1.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace gtrader::execution_projection {

struct MemoryGatewayV1;
// Opt-in ranges for standalone grouped simulation. Each strategy maps
// quote N to intent base+N; a repeated intent is still forbidden.
struct GroupIntentRangeV1 { std::uint64_t base{},max_sequence{}; };

// Process-local, single-use right to bind the venue's receiver thread.
// Does not survive owner replacement or authorize network access.
class MemoryReceiverPermitV1 {
  friend class InMemoryExecutionV1;
  friend class SimulatedCounterV1;
  std::uint64_t session_{};
  explicit MemoryReceiverPermitV1(std::uint64_t session) :session_(session) {}
public:
  MemoryReceiverPermitV1()=default;
  explicit operator bool() const noexcept { return session_!=0; }
};

// Normalized account view. The adapter resolves the broker's composite key
// to an unambiguous order reference within this scope before reconciliation.
struct CounterQueryScopeV1 {
  std::uint64_t tenant_id{},account_id{},venue_id{},instrument_id{},trading_day{};
  // Supplied once by an authenticated adapter for the stream cut, never
  // inferred from an order row or a session-local client reference.
  std::uint64_t venue_session_id{},producer_id{},partition_key{},epoch{};
  bool operator==(const CounterQueryScopeV1&) const =default;
};

enum class CounterOrderStatusV1 : std::uint8_t { Working=1,Filled,Cancelled,Rejected };

struct CounterOrderQueryV1 {
  std::uint64_t order_ref{};
  contracts::Side side{};
  std::int64_t limit_price_ticks{};
  std::uint64_t lots{},filled{},working{};
  CounterOrderStatusV1 status{};
  bool operator==(const CounterOrderQueryV1&) const =default;
};

// Independent evidence at one simulated cut. The order count and position
// come from the account. The complete request/report stream supplies its
// own coverage (facts and last_source), including the initial sequence one.
// No broker query is expected to return an internal risk reservation.
struct CounterCoverageV1 {
  std::size_t orders{},facts{};
  std::uint64_t last_source{1};
  std::int64_t position{};
  CounterQueryScopeV1 scope{};
  bool operator==(const CounterCoverageV1&) const =default;
};

// Offline long-only account, fixed integer minor units per lot.
struct CounterFundingV1 {
  std::uint64_t opening_balance{},margin_per_lot{},fee_per_fill_lot{};
};

struct CounterAllocationV1 {
  std::uint64_t book_id{},quote_sequence{};
  ems::RoutePlanV1 plan{};
};

struct CounterAccountProofV1 {
  // Each independent response carries its own authenticated stream boundary.
  CounterCoverageV1 funds_cut{},allocation_cut{},position_cut{};
  std::uint64_t balance{},available{},used_margin{},frozen_margin{};
  // Private allocation journal in submission order.
  std::span<const CounterAllocationV1> allocations{};
};

struct CounterOrderV1 {
  MemoryRouteFactV1 submit{};
  std::uint64_t filled{},cancel_request_id{};
  bool accepted{},cancelled{},rejected{};
  bool operator==(const CounterOrderV1&) const =default;

  // Both the owner and the final receiver reserve a slot per possible
  // single-lot fill plus any remaining acceptance and cancellation events.
  // A cancelled residual retains its late-fill slots until a verified cut.
  [[nodiscard]] std::uint64_t credits() const noexcept {
    const auto remaining=submit.plan.lots-filled;
    if (!remaining || rejected) return 0;
    if (cancelled) return remaining;
    return remaining+!accepted+!cancel_request_id+1;
  }
};

// A single simulated venue session, kept alive across trading-owner replacement.
// Before fencing, only the serialized venue writer may inspect the spans.
// Once fenced, all entries are immutable for the lifetime of this counter.
class SimulatedCounterV1 {
  enum class State : std::uint8_t { Invalid,Open,Busy,Fenced,Claimed,Disputed };
  static_assert(std::atomic<State>::is_always_lock_free);
  std::atomic<State> state_{State::Invalid};
  const MemoryScopeV1 scope_;
  const std::optional<CounterFundingV1> funding_;
  std::shared_ptr<MemoryGatewayV1> gateway_;
  const std::uint64_t max_lots_;
  std::vector<CounterOrderV1> orders_;
  // Immutable slots after publication. The gateway holds the allocation
  // alive for outstanding reports even after the venue stops.
  std::shared_ptr<std::vector<MemoryRouteFactV1>> storage_;
  std::span<MemoryRouteFactV1> facts_;
  // Keys select a slot, never replace the full payload comparison.
  // Independent producer namespaces. Both address the same bounded fact log.
  std::array<runtime::FixedIndexV1<1>,2> events_;
  std::vector<GroupIntentRangeV1> group_intents_;
  runtime::FixedIndexV1<1> executions_,plans_,intents_,order_ids_,reservations_,tokens_,quotes_;
  std::size_t order_count_{},fact_count_{};
  std::uint64_t last_source_{1},reserved_{};
  // Observe the authorized receiver even on a poll, cancel or replay.
  // No such call can turn an expired book into a fresh one on rollback.
  std::uint64_t quote_barrier_{},receiver_ns_{};
  void observe(std::uint64_t now_ns) noexcept {
    if (now_ns>receiver_ns_) receiver_ns_=now_ns;
  }
  [[nodiscard]] bool fresh(const MemoryDispatchTimeV1& timing,
                           std::uint64_t now_ns) const noexcept {
    return now_ns>=receiver_ns_ && timing.fresh(now_ns,quote_barrier_);
  }
  std::int64_t position_{};
  // A shorter response cannot erase knowledge of an unseen tail.
  std::size_t required_orders_{},required_facts_{};
  std::uint64_t required_source_{1};

  friend class InMemoryExecutionV1;
  friend class CounterRecoveryV1;
  friend class FencedCounterV1;
  friend class LeasedCounterV1;
  // Cold construction uses the blank endpoint's own preallocated book.
  // The endpoint stays Busy until the entire checked book is published.
  struct Staging;
  SimulatedCounterV1(MemoryScopeV1 scope,std::uint64_t maximum)
      :scope_(scope),max_lots_(maximum) {}
  [[nodiscard]] bool reserve_blank(std::size_t orders,std::size_t facts) noexcept;
  void dispute() noexcept {
    auto expected=State::Fenced;
    (void)state_.compare_exchange_strong(expected,State::Disputed);
  }
  [[nodiscard]] bool disputed() const noexcept { return state_.load()==State::Disputed; }
  [[nodiscard]] State compare_cut(CounterCoverageV1 coverage,
                                  std::span<const CounterOrderQueryV1> query,
                                  const CounterAccountProofV1* proof) const noexcept;
  [[nodiscard]] State compare_account(CounterCoverageV1 local,
      const CounterAccountProofV1* proof) const noexcept;
  // Only the independent final receiver owns a report window. Its ledger
  // cannot drain, so a live request needs space for all remaining outcomes.
  struct ReportWindow {
    std::uint64_t held{},late{},through{};
    std::vector<std::uint64_t> cancelled_at;
  };
public:
  // Isolated consumes one unsafe delivery. Keep polling for protective
  // cancels. Only Empty establishes that a valid receiver saw no work.
  enum class Record { Busy,Rejected,Recorded };
  enum class Receive { Empty,Accepted,Isolated,Rejected,Busy };
private:
  // The caller owns State::Busy across both authorization and mutation.
  [[nodiscard]] Receive receive_owned(std::uint64_t now_ns,MemoryRouteFactV1&,
      std::uint64_t* reference,MemoryDispatchTimeV1* origin,
      std::uint64_t last_quote,bool isolated) noexcept;
  [[nodiscard]] Record record_owned(const MemoryRouteFactV1&) noexcept;
  [[nodiscard]] bool append(const MemoryRouteFactV1& fact,ReportWindow* window=nullptr) noexcept;
  [[nodiscard]] bool apply_report(CounterOrderV1& order,
                                  const MemoryRouteFactV1& fact) noexcept;
public:
  SimulatedCounterV1(MemoryScopeV1 scope,std::uint64_t max_lots,
                     std::size_t max_orders,std::size_t max_facts,
                     std::optional<CounterFundingV1> funding=std::nullopt,
                     std::span<const GroupIntentRangeV1> group_intents={});
  ~SimulatedCounterV1();
  // Bind once on the receiving thread before polling. No first-poller claim.
  [[nodiscard]] bool bind_receiver(MemoryReceiverPermitV1 permit) noexcept;
  // Sole counter thread only. Never waits for a command or storage.
  // Directory-bound sessions require the original reference output.
  // Pass the receiver's observation time, never the time of enqueue.
  // Forwarding to another endpoint requires the original timing evidence.
  [[nodiscard]] Receive try_receive(std::uint64_t now_ns,MemoryRouteFactV1& received,
      std::uint64_t* reference=nullptr,MemoryDispatchTimeV1* origin=nullptr) noexcept;
  // Retry only Busy, retaining the original report until all preceding
  // commands have been received. Rejected requires reconciliation.
  [[nodiscard]] Record try_record(const MemoryScopeV1&,const MemoryRouteFactV1&) noexcept;
  // Private, fresh simulation only. The receiver must have independent
  // terminal evidence excluding further fills, not just a cancel ACK.
  // The exact cumulative query and source cut are bound to this session.
  [[nodiscard]] bool seal_cancel(const MemoryScopeV1&,const CounterOrderQueryV1&,
      std::uint64_t cancel_request,std::uint64_t through) noexcept;
  // In bound mode only the receiver may generate reports via record().
  // Input has no sidecar delivery sequence. An exact repeat is idempotent.
  [[nodiscard]] bool record(const MemoryScopeV1& source,const MemoryRouteFactV1& fact) noexcept;
  // Closed only after comparing each order to an independent query at
  // the same cut. An empty view cannot validate a nonempty account.
  // A funded stream also requires same-cut cash and private allocations.
  // For a bound endpoint, retire the sender before submitting final evidence.
  // An endpoint seeded by normalized account queries cannot grant a
  // private-stream claim. Its successor must reconcile through the issuer.
  [[nodiscard]] bool fence_and_close(CounterCoverageV1 expected,
      std::span<const CounterOrderQueryV1> query={},
      const CounterAccountProofV1* proof=nullptr) noexcept;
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

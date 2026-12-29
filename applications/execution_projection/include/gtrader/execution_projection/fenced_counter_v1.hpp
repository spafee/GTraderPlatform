#pragma once

#include <gtrader/execution_projection/simulated_counter_v1.hpp>

#include <gtrader/execution_projection/window_guard_v1.hpp>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace gtrader::execution_projection {

class CounterParentAllocationV1;
struct CounterReferenceRangeV1;

enum class CounterDispatchV1 : std::uint8_t { Applied,Replay,Fenced,Busy,Rejected,Isolated };

// Offline, one final receiver per scope. The controller binds a fresh channel
// to one authenticated connection after independent authorization and account
// reconciliation. Remote input must never select or carry a Channel object.
// All callers use this same receiver. Its loss requires external recovery.
class FencedCounterV1 {
  using Word=std::uint64_t;
public:
  class Channel {
    friend class FencedCounterV1;
    Word receiver_,term_;
    Channel(Word receiver,Word term) :receiver_(receiver),term_(term) {}
  public:
    Channel(const Channel&)=delete;
    Channel& operator=(const Channel&)=delete;
    Channel(Channel&& from) noexcept
        :receiver_(std::exchange(from.receiver_,0)),term_(from.term_) {}
  };

  // A local comparison point, never proof of a complete external query.
  struct Cut {
    const MemoryScopeV1 scope;
    const Word term,last_quote,quote_barrier;
    // Independent of the feed. Replays and protective cancels can advance it.
    const Word receiver_ns;
    const std::size_t orders,facts;
    const std::int64_t position;
    const Word reserved;
    const bool isolated;
    // Process-local provenance. A detached history can only support lookup.
    const bool inspection_only;
    bool operator==(const Cut&) const=default;
  private:
    friend class FencedCounterV1;
    const Word receiver_;
    explicit Cut(const FencedCounterV1& end) noexcept;
  };

  // One revoked receiver's published prefix. Keep this handle alive while
  // reading the span. Later reports can invalidate cut for activation but
  // never change these slots, even if the receiver is subsequently replaced.
  struct History {
    const Cut cut;
    [[nodiscard]] std::span<const MemoryRouteFactV1> facts() const noexcept {
      return std::span<const MemoryRouteFactV1>(*storage_).first(cut.facts);
    }
  private:
    friend class FencedCounterV1;
    const std::shared_ptr<const std::vector<MemoryRouteFactV1>> storage_;
    explicit History(const FencedCounterV1& end) noexcept;
  };

  FencedCounterV1(MemoryScopeV1 scope,Word max_lots,std::size_t orders,std::size_t facts);
  // Opt in to same-tick fan-out for disjoint prevalidated intent ranges.
  FencedCounterV1(MemoryScopeV1 scope,Word max_lots,std::size_t orders,std::size_t facts,
                  std::span<const GroupIntentRangeV1> ranges);

  // Cold control only. A failed revoke does not establish isolation. A
  // report arriving after cut() invalidates that comparison before activate.
  [[nodiscard]] bool revoke(const Channel& prior) noexcept;
  // Diagnostic only. A live observation is never an activation cut.
  [[nodiscard]] std::optional<Word> active_reserved(const Channel&) noexcept;
  [[nodiscard]] std::optional<Cut> cut() noexcept;
  [[nodiscard]] std::optional<History> history() noexcept;
  // Offline, detached inspection of a retained direct-receiver prefix.
  // Revalidate the facts in order. This object never has an open turn,
  // cannot receive reports or be activated, even by a group handoff.
  [[nodiscard]] static std::unique_ptr<FencedCounterV1> inspect_archive(
      MemoryScopeV1,Word max_lots,Word term,Word quote_barrier,Word receiver_ns,
      std::span<const MemoryRouteFactV1> facts);
  // Both coordinates of the authoritative feed cutoff are required.
  [[nodiscard]] std::optional<Channel> activate(const Cut& verified,Word next_term,
      Word last_quote,Word quote_barrier,Word receiver_barrier_ns=0) noexcept;
  // Opt-in direct receiver for a fixed daily grant. A trusted coordinator
  // binds each connection to a strictly increasing process incarnation.
  // The control thread serializes activation with updates of both guards.
  // No fallback to unguarded activation, including after revocation.
  [[nodiscard]] std::optional<Channel> activate_window(const Cut& verified,Word next_term,
      Word last_quote,Word quote_barrier,Word receiver_barrier_ns,
      std::shared_ptr<const WindowGuardV1> guard,Word first_order) noexcept;
  // Busy has no effect. A submit without room for all its reports is
  // rejected before admission. Never move a request to a new connection.
  // The trusted adapter supplies the original timing and a current clock
  // reading on each new submit. Replays and cancels need no new quote.
  [[nodiscard]] CounterDispatchV1 try_command(const Channel& bound,Word claimed_term,
      const MemoryScopeV1& source,const MemoryRouteFactV1& command,
      const MemoryDispatchTimeV1& timing,Word now_ns) noexcept;
  // Independent trusted report input remains live during a handoff.
  [[nodiscard]] CounterDispatchV1 try_report(const MemoryScopeV1& source,
                                             const MemoryRouteFactV1& report) noexcept;
private:
  friend class LeasedCounterV1;
  friend class MemoryBusinessGroupV1;
  // The caller has checked the complete, disjoint scope set and the owner.
  static std::vector<Channel> activate_group(std::span<const History>,
      std::span<FencedCounterV1* const>,Word,Word,bool);
  // Independent in-memory evidence for a previously completed order. A
  // current channel and a matching live receiver order are both required.
  [[nodiscard]] Word protective_remaining(const Channel&,Word term,const MemoryScopeV1&,
      const MemoryRouteFactV1& original,Word request,Word now) noexcept;
  Channel install(Word,Word,Word,Word) noexcept;
  // A restarted lease consumes only the reconciled owner's queue.
  [[nodiscard]] CounterDispatchV1 receive(const Channel&,Word claimed_term,Word now_ns,
      MemoryRouteFactV1&,Word& reference) noexcept;
  // A leased command supplies a range. Its preallocated slot is null
  // when the directory or strategy rejected it before this turn.
  [[nodiscard]] CounterDispatchV1 dispatch(const Channel&,Word,const MemoryScopeV1&,
      const MemoryRouteFactV1&,const MemoryDispatchTimeV1&,Word now_ns,
      Word* recorded,Word reference,const CounterReferenceRangeV1* range=nullptr) noexcept;
  [[nodiscard]] CounterDispatchV1 report(const MemoryScopeV1&,const MemoryRouteFactV1&,
      const CounterParentAllocationV1* parents,Word first_order) noexcept;
  [[nodiscard]] std::optional<Channel> activate_impl(const Cut&,Word,Word,Word,Word,
      std::shared_ptr<const WindowGuardV1>,Word) noexcept;
  std::shared_ptr<const WindowGuardV1> guard_;
  Word first_order_{};
  struct Turn;
  SimulatedCounterV1 venue_;
  SimulatedCounterV1::ReportWindow window_;
  const Word receiver_;
  Word term_{},last_quote_{};
  // Sparse slots retired before this grant. Quiet quotes in the current
  // term can advance last_quote_ without spending another slot.
  Word sparse_floor_{};
  // Minimum time for the next grant, never the current queue's cutoff.
  Word last_feed_ns_{},tick_receive_ns_{},tick_exchange_ns_{};
  bool active_{},isolated_{},inspection_{};
  [[nodiscard]] bool current(const Channel& channel) const noexcept;
  [[nodiscard]] CounterDispatchV1 append(const MemoryRouteFactV1& fact) noexcept;
};

} // namespace gtrader::execution_projection

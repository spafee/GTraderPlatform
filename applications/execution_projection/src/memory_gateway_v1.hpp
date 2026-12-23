#pragma once

#include <gtrader/execution_projection/counter_parent_allocation_v1.hpp>
#include <gtrader/execution_projection/in_memory_execution_v1.hpp>
#include <gtrader/execution_projection/memory_route_fact_v1.hpp>
#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>

#include <atomic>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

namespace gtrader::execution_projection {

class CounterStrategyDirectoryV1;

// One shared, volatile endpoint. Shared ownership changes only at cold
// binding and teardown. The two hot paths never copy a shared_ptr.
struct MemoryGatewayV1 {
  enum class Turn : std::uint8_t { Idle,Offering,Reporting,Retired,FinalReport,Closed,Lost,Gone };
  static_assert(std::atomic<Turn>::is_always_lock_free);
  const std::uint64_t identity,initial_event;
  // A thread that exits loses its cookie even if its OS ID is recycled.
  inline static thread_local std::uint64_t local_receiver{};
  std::uint64_t receiver{};
  std::atomic<bool> sender_alive{true};
  std::shared_ptr<std::atomic<bool>> carry_block;
  std::shared_ptr<WindowGuardV1> remote_guard;
  const std::thread::id sender{std::this_thread::get_id()};
  // An order's original submit is immutable. Retain the slots through
  // teardown, including requests the receiver did not manage to take.
  using Route=InMemoryExecutionV1::Session::Route;
  std::shared_ptr<const std::vector<Route>> routes;
  struct Request {
    const MemoryRouteFactV1* submit{};
    std::uint64_t cancel{};
    MemoryDispatchTimeV1 timing;
    [[nodiscard]] MemoryRouteFactV1 fact() const noexcept {
      if (!cancel) return *submit;
      return {0,MemoryRouteKindV1::CancelRequest,submit->plan,submit->quote_sequence,
              0,cancel,0,cancel};
    }
  };
  // Each slot can submit and cancel once. Keep the command order even
  // when its sidecar record reaches storage before the venue receives it.
  // One write per private order. Publish through last, after the
  // receiver has irrevocably closed this order to new executions.
  struct FinalCancel {
    std::uint64_t plan{};
    std::atomic<std::uint64_t> through{};
  };
  std::vector<FinalCancel> final_cancels;
  std::vector<Request> commands;
  std::size_t issued{};
  runtime::BoundedSpscQueueV1<const Request*> requests;
  // Sender writes the slot once before publishing the queue entry. The
  // consumer only reads that immutable slot after acquiring the entry.
  std::shared_ptr<const CounterStrategyDirectoryV1> directory;
  std::shared_ptr<const CounterParentAllocationV1> parents;
  std::uint64_t parent_end{};
  CounterParentAllocationV1::Working working_parents;
  std::vector<std::uint64_t> references;
  std::atomic<Turn> turn{Turn::Idle};
  // Single writer under Offering. Read only after retirement or shutdown.
  std::uint64_t last_quote{},quote_barrier{};
  // Receiver time is independent of the sender's feed cutoff. Empty
  // polls can overlap retirement, so the cold successor reads an atomic.
  static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
  std::atomic<std::uint64_t> receiver_ns{};
  // Acquire published before reading either the reference or its payload.
  // No slot is reused within a session.
  std::shared_ptr<const std::vector<MemoryRouteFactV1>> facts;
  std::vector<std::size_t> report_slots;
  std::atomic<std::size_t> published{};
  // Only the storage worker writes this, once per verified batch.
  std::atomic<std::uint64_t> verified{};
  // Receiver and owner use their exclusive turn. A rejected post-cut
  // report stays with its source and never occupies a publication slot.
  bool query_bound{};
  std::atomic<bool> disputed{};
  std::size_t recovered_facts{};
  std::optional<MemoryRouteFactV1> conflict;

  MemoryGatewayV1(std::uint64_t session,std::uint64_t initial,
                  std::size_t orders,std::size_t report_count,bool terminal_cancels)
      :identity(session),initial_event(initial),final_cancels(terminal_cancels ? orders : 0),
       commands(orders*2),requests(orders*2),
       report_slots(report_count) {}

  [[nodiscard]] bool on_receiver() const noexcept {
    return receiver && receiver==local_receiver;
  }

  [[nodiscard]] bool confirmed(const MemoryRouteFactV1& fact) const noexcept {
    return fact.source_sequence>=2 &&
           fact.source_sequence-2<published.load(std::memory_order_acquire) &&
           (*facts)[report_slots[fact.source_sequence-2]]==fact;
  }
};

} // namespace gtrader::execution_projection

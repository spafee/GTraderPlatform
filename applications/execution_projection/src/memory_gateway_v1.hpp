#pragma once

#include <gtrader/execution_projection/counter_parent_allocation_v1.hpp>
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
  const std::thread::id sender{std::this_thread::get_id()};
  struct Request {
    MemoryRouteFactV1 fact;
    MemoryDispatchTimeV1 timing;
  };
  runtime::BoundedSpscQueueV1<Request> requests;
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
  // Acquire published before reading either the reference or its payload.
  // No slot is reused within a session.
  std::shared_ptr<const std::vector<MemoryRouteFactV1>> facts;
  std::vector<std::size_t> report_slots;
  std::atomic<std::size_t> published{};
  // Receiver and owner use their exclusive turn. A rejected post-cut
  // report stays with its source and never occupies a publication slot.
  bool query_bound{};
  std::atomic<bool> disputed{};
  std::size_t recovered_facts{};
  std::optional<MemoryRouteFactV1> conflict;

  MemoryGatewayV1(std::uint64_t session,std::uint64_t initial,
                  std::size_t orders,std::size_t report_count)
      :identity(session),initial_event(initial),requests(orders*2),report_slots(report_count) {}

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

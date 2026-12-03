#pragma once

#include <gtrader/runtime/event_envelope.hpp>
#include <gtrader/runtime/single_producer_admission_v1.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

namespace gtrader::runtime {

enum class PartitionSubmitStatusV1 : std::uint8_t {
  Accepted,InvalidConfig,WrongThread,Faulted,InvalidEnvelope,
  WrongTenant,WrongPartition,WrongProducer,Duplicate,Gap,
  Backpressure,SequenceExhausted,Closed
};
enum class PartitionDrainStatusV1 : std::uint8_t {
  Drained,Empty,InvalidConfig,WrongThread,Faulted,InvalidCallback,
  PrepareFailed,Backpressure
};
enum class PartitionPrepareStatusV2 : std::uint8_t {
  Ready,RetryLater,Fatal
};

struct PartitionTransitionV1 {
  void* context{};
  bool (*prepare)(void*,const EventEnvelopeV1&) noexcept{};
  void (*commit)(void*,const EventEnvelopeV1&) noexcept{};
};
struct PartitionTransitionV2 {
  void* context{};
  // RetryLater must leave no published request or business mutation. Ready
  // reserves all fallible capacity before the infallible commit callback.
  PartitionPrepareStatusV2 (*prepare)(
      void*,const EventEnvelopeV1&) noexcept{};
  void (*commit)(void*,const EventEnvelopeV1&) noexcept{};
};

// Single producer, single owner, one tenant/partition/producer. The ring is
// volatile and does not grant external-send authority.
class InMemoryPartitionExecutorV1 {
  friend class InMemoryPartitionEventLoopV1;
  SingleProducerAdmissionV1 submission_;
  void latch_fault() noexcept;
  std::uint64_t tenant_{},partition_{},producer_{};
  std::size_t capacity_{},mask_{};
  std::vector<EventEnvelopeV1> slots_;
  alignas(64) std::atomic<std::uint64_t> head_{};
  alignas(64) std::atomic<std::uint64_t> tail_{};
  std::atomic<bool> faulted_{};
  std::thread::id producer_thread_,owner_thread_;
  bool producer_bound_{},owner_bound_{};
  std::uint64_t next_sequence_{};
  bool exhausted_{};
  bool valid_{};
public:
  InMemoryPartitionExecutorV1(std::uint64_t tenant,
      std::uint64_t partition,std::uint64_t producer,
      std::uint64_t first_sequence,std::size_t capacity);
  InMemoryPartitionExecutorV1(const InMemoryPartitionExecutorV1&)=delete;
  InMemoryPartitionExecutorV1& operator=(const InMemoryPartitionExecutorV1&)=delete;
  // A fatal owner transition makes the partition unavailable to callers.
  [[nodiscard]] bool healthy() const noexcept { return valid_ && !faulted(); }
  [[nodiscard]] bool bind_producer() noexcept;
  [[nodiscard]] bool bind_owner() noexcept;
  [[nodiscard]] bool submissions_closed() const noexcept {
    return submission_.closed();
  }
  [[nodiscard]] bool faulted() const noexcept {
    return faulted_.load(std::memory_order_acquire);
  }
  // Bounded, approximate occupancy sample. Never use as an admission,
  // durable-authority or Gateway-send decision; queue operations own those.
  [[nodiscard]] std::size_t pending() const noexcept;
  [[nodiscard]] PartitionSubmitStatusV1 try_submit(
      const EventEnvelopeV1& event) noexcept;
  [[nodiscard]] PartitionDrainStatusV1 drain_one(
      PartitionTransitionV1 transition) noexcept;
  [[nodiscard]] PartitionDrainStatusV1 drain_one_v2(
      PartitionTransitionV2 transition) noexcept;
};

} // namespace gtrader::runtime

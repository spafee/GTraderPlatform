#pragma once

#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>
#include <gtrader/runtime/message_wire_v1.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <thread>
#include <vector>

namespace gtrader::runtime {

struct MessageBusSubscriptionV1 {
  std::uint64_t tenant{};
  std::uint32_t kind{};
  std::size_t capacity{};
};

// Zero partition or producer selects any value in that dimension.
struct MessageBusSubscriptionV2 {
  std::uint64_t tenant{};
  std::uint32_t kind{};
  std::size_t capacity{};
  std::uint64_t partition_key{};
  std::uint64_t producer_id{};
};

enum class MessageBusPublishStatusV1 : std::uint8_t {
  Published,Backpressure,NoSubscriber,InvalidFrame,WrongThread,Unavailable
};

struct MessageBusFrontV1 {
  QueueStatusV1 status{QueueStatusV1::InvalidConfig};
  RuntimeMessageViewV1 message{};
};

// One producer, with one consumer endpoint per configured subscription index.
// Join all endpoints before destruction. Technical delivery is volatile.
class InProcessMessageBusV1 {
public:
  explicit InProcessMessageBusV1(std::span<const MessageBusSubscriptionV1> config);
  explicit InProcessMessageBusV1(std::span<const MessageBusSubscriptionV2> config);
  ~InProcessMessageBusV1();
  InProcessMessageBusV1(const InProcessMessageBusV1&)=delete;
  InProcessMessageBusV1& operator=(const InProcessMessageBusV1&)=delete;

  [[nodiscard]] bool valid() const noexcept { return !subscriptions_.empty(); }
  [[nodiscard]] QueueStatusV1 bind_producer() noexcept;
  [[nodiscard]] QueueStatusV1 bind_consumer(std::size_t subscription) noexcept;
  // Backpressure leaves every matching subscription untouched.
  [[nodiscard]] MessageBusPublishStatusV1 try_publish(
      const RuntimeMessageViewV1& message) noexcept;
  // The payload is borrowed until discard or destruction.
  [[nodiscard]] MessageBusFrontV1 front(std::size_t subscription) noexcept;
  [[nodiscard]] QueueStatusV1 discard_front(std::size_t subscription) noexcept;

private:
  struct Subscription;
  std::vector<std::unique_ptr<Subscription>> subscriptions_;
  std::atomic<std::uint8_t> producer_state_{};
  std::thread::id producer_{};
  bool faulted_{};
};

} // namespace gtrader::runtime

#pragma once

#include <gtrader/execution_projection/ingress_projection_bridge_v1.hpp>
#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <thread>

namespace gtrader::execution_projection {

enum class BridgeBindStatusV1 : std::uint8_t {
  Bound,WrongThread,Invalid
};
enum class BridgePublishStatusV1 : std::uint8_t {
  Accepted,Full,NotResolved,WrongThread,Invalid,Closed
};
enum class BridgeTakeStatusV1 : std::uint8_t {
  Taken,Empty,WrongThread,Invalid,ProducerFaulted
};
struct BridgeTakeResultV1 {
  BridgeTakeStatusV1 status{BridgeTakeStatusV1::Invalid};
  std::optional<ResolvedIngressEventV1> event;
};

// The one producer publishes copied, route-resolved values. The business
// owner polls without allocation, journal access or waiting on the producer.
// The producer must be stopped and joined before destroying this ring.
class OwnedIngressBridgeV1 {
  enum class ProducerState : std::uint8_t {
    Unbound,Binding,Bound,Finished,Failed
  };
  runtime::BoundedSpscQueueV1<ResolvedIngressEventV1> queue_;
  // States from Bound onward publish the producer identity.
  std::atomic<ProducerState> producer_state_{ProducerState::Unbound};
  const std::thread::id owner_;
  std::thread::id producer_{};
  const bool valid_;
  [[nodiscard]] bool end_production(ProducerState final_state) noexcept;
public:
  explicit OwnedIngressBridgeV1(std::size_t capacity);
  OwnedIngressBridgeV1(const OwnedIngressBridgeV1&)=delete;
  OwnedIngressBridgeV1& operator=(const OwnedIngressBridgeV1&)=delete;
  [[nodiscard]] bool healthy() const noexcept { return valid_; }
  [[nodiscard]] BridgeBindStatusV1 bind_producer() noexcept;
  [[nodiscard]] BridgePublishStatusV1 try_publish(
      const ResolveIngressResultV1& resolved) noexcept;
  // The bound producer calls this after all upstream work is settled and all
  // resolved events have been published. A full queue can still be drained.
  [[nodiscard]] bool finish_producing() noexcept;
  // A producer with unresolved upstream work closes with failure. The owner
  // receives already-published events before observing ProducerFaulted.
  [[nodiscard]] bool fail_producing() noexcept;
  [[nodiscard]] BridgeTakeResultV1 try_take() noexcept;
  [[nodiscard]] bool drained() const noexcept;
  [[nodiscard]] std::size_t pending() const noexcept;
};

} // namespace gtrader::execution_projection

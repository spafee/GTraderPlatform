#pragma once

#include <gtrader/execution_projection/ingress_projection_bridge_v1.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <thread>
#include <vector>

namespace gtrader::execution_projection {

enum class BridgeBindStatusV1 : std::uint8_t {
  Bound,WrongThread,Invalid
};
enum class BridgePublishStatusV1 : std::uint8_t {
  Accepted,Full,NotResolved,WrongThread,Invalid
};
enum class BridgeTakeStatusV1 : std::uint8_t {
  Taken,Empty,WrongThread,Invalid
};
struct BridgeTakeResultV1 {
  BridgeTakeStatusV1 status{BridgeTakeStatusV1::Invalid};
  std::optional<ResolvedIngressEventV1> event;
};

// The one producer publishes copied, route-resolved values. The business
// owner polls without allocation, journal access or waiting on the producer.
// The producer must be stopped and joined before destroying this ring.
class OwnedIngressBridgeV1 {
  std::vector<std::optional<ResolvedIngressEventV1>> slots_;
  alignas(64) std::atomic<std::uint64_t> head_{};
  alignas(64) std::atomic<std::uint64_t> tail_{};
  // 0 unbound, 1 binding, 2 bound. Readers acquire 2 before producer_.
  std::atomic<std::uint8_t> producer_state_{};
  const std::thread::id owner_;
  std::thread::id producer_{};
  const bool valid_;
public:
  explicit OwnedIngressBridgeV1(std::size_t capacity);
  OwnedIngressBridgeV1(const OwnedIngressBridgeV1&)=delete;
  OwnedIngressBridgeV1& operator=(const OwnedIngressBridgeV1&)=delete;
  [[nodiscard]] bool healthy() const noexcept { return valid_; }
  [[nodiscard]] BridgeBindStatusV1 bind_producer() noexcept;
  [[nodiscard]] BridgePublishStatusV1 try_publish(
      const ResolveIngressResultV1& resolved) noexcept;
  [[nodiscard]] BridgeTakeResultV1 try_take() noexcept;
  [[nodiscard]] std::size_t pending() const noexcept;
};

} // namespace gtrader::execution_projection

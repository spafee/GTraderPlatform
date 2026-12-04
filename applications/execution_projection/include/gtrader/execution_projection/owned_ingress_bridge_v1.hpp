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
  std::optional<IngressAuthorityRevocationV1> revocation;
  std::uint64_t authority_generation{1};
};

// The one producer publishes route-resolved credentials and source revocations
// in one ordered stream. The business owner polls without allocation, journal
// access or waiting on the producer. The producer must be stopped and joined
// before destroying this ring.
class OwnedIngressBridgeV1 {
  enum class ProducerState : std::uint8_t {
    Unbound,Binding,Bound,Finished,Failed
  };
  struct Message {
    std::optional<ResolvedIngressEventV1> event;
    std::optional<IngressAuthorityRevocationV1> revocation;
    std::uint64_t authority_generation{1};
  };
  runtime::BoundedSpscQueueV1<Message> queue_;
  // States from Bound onward publish the producer identity.
  std::atomic<ProducerState> producer_state_{ProducerState::Unbound};
  std::atomic_flag setup_lock_=ATOMIC_FLAG_INIT;
  const std::thread::id owner_;
  std::thread::id producer_{};
  AppliedIngressProjectionV1* authority_{};
  // Reserved terminal control slot used only when an ordered revocation cannot
  // fit in the ordinary queue. Published before ProducerState::Failed.
  std::optional<IngressAuthorityRevocationV1> terminal_revocation_;
  const bool valid_;
  [[nodiscard]] bool end_production(ProducerState final_state) noexcept;
public:
  explicit OwnedIngressBridgeV1(std::size_t capacity);
  OwnedIngressBridgeV1(const OwnedIngressBridgeV1&)=delete;
  OwnedIngressBridgeV1& operator=(const OwnedIngressBridgeV1&)=delete;
  [[nodiscard]] bool healthy() const noexcept { return valid_; }
  [[nodiscard]] BridgeBindStatusV1 bind_producer() noexcept;
  [[nodiscard]] BridgeBindStatusV1 bind_authority(
      AppliedIngressProjectionV1& projection) noexcept;
  [[nodiscard]] std::uint64_t capture_authority_generation() const noexcept;
  [[nodiscard]] BridgePublishStatusV1 try_publish(
      const ResolveIngressResultV1& resolved,
      std::uint64_t authority_generation=1) noexcept;
  [[nodiscard]] BridgePublishStatusV1 try_publish_revocation(
      execution::IngressStreamV1 stream,
      execution::IngressFileIdentityV1 file,
      std::uint64_t authority_generation) noexcept;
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

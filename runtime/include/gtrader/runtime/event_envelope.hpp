#pragma once

#include <cstdint>

namespace gtrader::runtime {

// Logical event metadata, not a wire format or a durable log record.
// An Event ID must be unique within its producer namespace. Sequence is
// monotonically increasing only within a single producer/partition pair.
struct EventEnvelopeV1 {
  std::uint64_t event_id{};
  std::uint64_t tenant_id{};
  std::uint64_t partition_key{};
  std::uint64_t producer_id{};
  std::uint64_t producer_sequence{};
  std::uint64_t correlation_id{};
  std::uint64_t causation_id{};
  std::uint32_t schema_version{1};

  [[nodiscard]] constexpr bool valid() const noexcept {
    return event_id != 0 && tenant_id != 0 && partition_key != 0 &&
           producer_id != 0 && producer_sequence != 0 && schema_version == 1;
  }
};

// A consumer can derive a unique idempotency scope from this tuple. A
// globally unique uint64 event_id is deliberately NOT assumed.
struct EventIdentityV1 {
  std::uint64_t tenant_id{};
  std::uint64_t producer_id{};
  std::uint64_t partition_key{};
  std::uint64_t event_id{};
  constexpr bool operator==(const EventIdentityV1&) const noexcept = default;
};

[[nodiscard]] constexpr EventIdentityV1 identity_of(
    const EventEnvelopeV1& value) noexcept {
  return {value.tenant_id, value.producer_id, value.partition_key, value.event_id};
}

} // namespace gtrader::runtime

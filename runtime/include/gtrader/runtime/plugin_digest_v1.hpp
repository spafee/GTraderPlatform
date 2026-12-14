#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <span>

#define GTRADER_RUNTIME_HAS_SHA256_PREFIX_V1 1

namespace gtrader::runtime {

// Hash a canonical, nonempty domain-owned byte encoding. Returns false and a
// zero digest if the platform crypto backend is unavailable.
[[nodiscard]] bool plugin_sha256_bytes_v1(
    std::span<const std::uint8_t> bytes,
    std::array<std::uint8_t,32>& digest) noexcept;

// Incremental SHA-256 of a serialized, append-only prefix. This computes
// an expected digest only. Callers still verify storage and its identity.
// A missing backend or failed update prevents further snapshots. Appending
// an empty span checks availability without changing a valid prefix.
class Sha256PrefixV1 {
  struct State;
  std::unique_ptr<State> state_;
public:
  Sha256PrefixV1() noexcept;
  ~Sha256PrefixV1();
  Sha256PrefixV1(Sha256PrefixV1&&) noexcept;
  Sha256PrefixV1(const Sha256PrefixV1&)=delete;
  Sha256PrefixV1& operator=(const Sha256PrefixV1&)=delete;
  [[nodiscard]] bool append(std::span<const std::uint8_t> bytes) noexcept;
  [[nodiscard]] std::uint64_t size() const noexcept;
  // Finalize a copy at exactly the nonempty byte cut. Failure returns
  // false with a zero digest and cannot consume the running state.
  [[nodiscard]] bool snapshot(std::uint64_t expected_size,
      std::array<std::uint8_t,32>& digest) const noexcept;
};

} // namespace gtrader::runtime

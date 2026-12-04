#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace gtrader::runtime {

// Hash a canonical, nonempty domain-owned byte encoding. Returns false and a
// zero digest if the platform crypto backend is unavailable.
[[nodiscard]] bool plugin_sha256_bytes_v1(
    std::span<const std::uint8_t> bytes,
    std::array<std::uint8_t,32>& digest) noexcept;

} // namespace gtrader::runtime

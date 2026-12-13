#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace gtrader::ems::detail {

// Lossless storage codec for nonempty, canonical GRO2 frames. The caller
// authenticates both images, their sizes and the corresponding generation.
// Decoding alone does not validate route history or grant send authority.
[[nodiscard]] std::optional<std::vector<std::uint8_t>> pack_history_v1(
    std::span<const std::uint8_t> canonical) noexcept;
[[nodiscard]] std::optional<std::vector<std::uint8_t>> unpack_history_v1(
    std::span<const std::uint8_t> packed,std::size_t logical_bytes) noexcept;

} // namespace gtrader::ems::detail

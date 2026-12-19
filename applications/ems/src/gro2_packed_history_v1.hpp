#pragma once

#include <gtrader/ems/gro2_frame_v1.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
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

// Internal cold decoder. Blocks are temporary, frame-aligned and ordered.
// The result is provisional until the entire stream passes canonicality
// checks and the caller verifies its independently trusted logical digest.
using HistoryBlockVisitorV1=std::function<bool(std::size_t,std::span<const std::uint8_t>)>;
[[nodiscard]] bool visit_history_v1(std::span<const std::uint8_t> packed,
    std::size_t logical_bytes,const HistoryBlockVisitorV1& visit) noexcept;

// Only for a previously decoded and authenticated canonical history whose
// full encoded contents have just matched. Checks the layout and one frame,
// without proving the other rows canonical. Not a recovery validator.
[[nodiscard]] std::optional<Gro2FrameV1> extract_verified_history_frame_v1(
    std::span<const std::uint8_t> packed,std::size_t logical_bytes,
    std::size_t frame_index) noexcept;

} // namespace gtrader::ems::detail

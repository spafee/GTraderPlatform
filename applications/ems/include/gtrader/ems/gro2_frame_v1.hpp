#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace gtrader::ems {

enum class Gro2KindV1 : std::uint16_t { Ready=1,Unknown=2 };
struct Gro2RecordV1 {
  Gro2KindV1 kind{Gro2KindV1::Ready};
  std::uint16_t version{1};
  std::array<std::uint64_t,48> fields{};
};
using Gro2FrameV1=std::array<std::uint8_t,404>;

// Wire format only. Decoding a frame never grants route or send authority.
[[nodiscard]] std::optional<Gro2FrameV1> encode_gro2(
    const Gro2RecordV1& record) noexcept;
[[nodiscard]] std::optional<Gro2RecordV1> decode_gro2(
    std::span<const std::uint8_t> frame) noexcept;

} // namespace gtrader::ems

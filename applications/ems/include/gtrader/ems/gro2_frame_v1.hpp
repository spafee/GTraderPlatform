#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace gtrader::ems {

enum class Gro2KindV1 : std::uint16_t { Ready=1,Unknown=2 };
inline constexpr std::uint16_t kGro2LiveProofVersion=4;
inline constexpr std::uint16_t kGro2PromotedProofVersion=5;
inline constexpr std::uint16_t kGro2CommonPluginProofVersion=6;
inline constexpr std::uint16_t kGro2CrossingProofVersion=7;
struct Gro2RecordV1 {
  Gro2KindV1 kind{Gro2KindV1::Ready};
  // V1: GRC1 empty-source route; V2: GRC1 plus expected Gateway session;
  // V3: GRC2 causal route. In V3, fields 13..21 identify the GRC2 ACK,
  // field 41 hashes its journal path, and fields 34..40 and 44..45 retain
  // manifest/registry identity. The GRC2 record carries its source cut.
  // V4 retains the V3 payload and requires a process-local QD1 proof at Claim.
  // V5 retains the 404-byte layout and commits a GQP1 proof fingerprint in
  // field 47. It does not itself authorize a fresh route or Gateway claim.
  // V6 uses the same layout but field 47 identifies a distinct GQP2 proof.
  // Its route and claim checks must never interpret that field as GQP1.
  // V7 is a disjoint Crossing Ready: 0..12 encode the original plan,
  // 13..17 bind CHH1, 18..21 select one external stream from the three-source
  // manifest, and 46 binds the expected venue session. 22..45 and 47 are zero.
  // Decoding any version grants no Gateway claim authority.
  std::uint16_t version{1};
  std::array<std::uint64_t,48> fields{};
};
using Gro2FrameV1=std::array<std::uint8_t,404>;

// The exact field constraints used by both encoding and decoding. No wire
// buffer or checksum is needed when validating a locally constructed record.
[[nodiscard]] bool valid_gro2_record_v1(const Gro2RecordV1& record) noexcept;
// Wire format only. Decoding a frame never grants route or send authority.
[[nodiscard]] std::optional<Gro2FrameV1> encode_gro2(
    const Gro2RecordV1& record) noexcept;
// Accepted bytes are canonical: encoding the result reproduces every byte.
// Future versions must also check any padding, reserved bits and extensions.
[[nodiscard]] std::optional<Gro2RecordV1> decode_gro2(
    std::span<const std::uint8_t> frame) noexcept;

} // namespace gtrader::ems

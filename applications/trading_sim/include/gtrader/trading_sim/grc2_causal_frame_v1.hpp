#pragma once

#include <gtrader/trading_sim/async_risk_oms_journal_v1.hpp>
#include <gtrader/execution/ingress_journal.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>

namespace gtrader::trading_sim {

struct Grc2IdentityV1 {
  std::uint64_t partition{},epoch{},preload_fingerprint{};
  bool operator==(const Grc2IdentityV1&) const = default;
};
struct Grc1PredecessorCutV1 {
  Grc1FileIdentityV1 file{};
  std::uint64_t sequence{},byte_size{};
  std::uint32_t prefix_crc32{};
  bool operator==(const Grc1PredecessorCutV1&) const = default;
};
// A genesis cut has zero sequence/bytes/CRC but still binds the exact
// registered source stream and file. Positive cuts are classified prefixes.
struct Grc2IngressCutV1 {
  execution::IngressStreamV1 stream{};
  execution::IngressFileIdentityV1 file{};
  std::uint64_t sequence{},byte_size{};
  std::uint32_t prefix_crc32{};
  bool operator==(const Grc2IngressCutV1& other) const noexcept {
    return stream.tenant_id==other.stream.tenant_id &&
           stream.producer_id==other.stream.producer_id &&
           stream.partition_key==other.stream.partition_key &&
           stream.epoch==other.stream.epoch &&
           file.device==other.file.device && file.inode==other.file.inode &&
           sequence==other.sequence && byte_size==other.byte_size &&
           prefix_crc32==other.prefix_crc32;
  }
};
struct Grc2SourceAuthorityV1 {
  std::uint64_t manifest_generation{},manifest_device{},manifest_inode{};
  std::uint32_t manifest_checksum{};
  std::uint64_t registry_device{},registry_inode{},registry_byte_size{};
  std::uint32_t registry_prefix_crc32{};
  // FNV-1a 64 over the bytes of path.string(), matching the GRO2 convention.
  std::uint64_t manifest_path_hash{},registry_path_hash{};
  bool operator==(const Grc2SourceAuthorityV1&) const = default;
};
struct Grc2RecordV1 {
  Grc2IdentityV1 identity{};
  std::uint64_t sequence{};
  Grc1PredecessorCutV1 predecessor{};
  Grc2IngressCutV1 ingress{};
  Grc2SourceAuthorityV1 source_authority{};
  RiskOmsCommandV1 command{};
  RiskOmsStatusV1 prepared_status{RiskOmsStatusV1::Invalid};
  std::uint64_t prospective_token{};
};

using Grc2FrameV1=std::array<std::uint8_t,380>;

[[nodiscard]] std::uint64_t grc2_path_hash_v1(
    const std::filesystem::path& path) noexcept;

[[nodiscard]] std::optional<Grc2FrameV1> encode_grc2(
    const Grc2RecordV1& record) noexcept;
[[nodiscard]] std::optional<Grc2RecordV1> decode_grc2(
    std::span<const std::uint8_t> frame,Grc2IdentityV1 expected_identity,
    std::uint64_t expected_sequence) noexcept;

} // namespace gtrader::trading_sim

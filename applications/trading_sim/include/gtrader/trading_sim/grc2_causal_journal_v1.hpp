#pragma once

#include <gtrader/trading_sim/grc2_causal_frame_v1.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

namespace gtrader::trading_sim {

struct Grc2JournalBindingV1 {
  Grc2IdentityV1 identity{};
  Grc1PredecessorCutV1 predecessor{};
  Grc2IngressCutV1 ingress_genesis{};
  Grc2SourceAuthorityV1 source_authority{};
  bool operator==(const Grc2JournalBindingV1&) const = default;
};
[[nodiscard]] bool valid_grc2_journal_binding(
    const Grc2JournalBindingV1& value) noexcept;
struct Grc2FileIdentityV1 {
  std::uint64_t device{},inode{};
  bool operator==(const Grc2FileIdentityV1&) const = default;
};
// Supplied only by a separately fsynced transition/commit witness. Sequence
// zero is the initial empty file; a positive cut is the last owner ACK.
struct Grc2JournalWitnessV1 {
  Grc2FileIdentityV1 file{};
  std::uint64_t sequence{},byte_cut{};
  std::uint32_t prefix_crc{},frame_crc{};
};
enum class Grc2JournalOpenModeV1 : std::uint8_t {
  CreateIfMissing,RecoverExisting
};
enum class Grc2JournalStatusV1 : std::uint8_t {
  Ready,InvalidConfig,Missing,AlreadyExists,WriterBusy,IoError,Corrupt,
  CapacityExceeded,BindingMismatch
};
struct Grc2JournalAckV1 {
  Grc2RecordV1 record{};
  std::uint64_t byte_cut{},device{},inode{};
  std::uint32_t frame_crc{},prefix_crc{};
};
struct Grc2JournalHooksV1 {
  std::size_t fail_write_after_bytes{};
  bool fail_data_sync{};
  bool fail_parent_sync{};
};

// Synchronous storage-thread component. The partition storage owner must
// invoke this only on its background thread, after validating the matching
// Ingress source prefix. No ACK is issued until the frame is fsync durable.
// An uncertain or torn tail fails closed on reopen; it is never truncated.
// A journal write result is private to the storage owner until its matching
// independent witness is durable. Never expose it as a business owner ACK.
class Grc2CausalJournalV1 {
  std::filesystem::path path_;
  Grc2JournalBindingV1 binding_{};
  Grc2JournalHooksV1 hooks_{};
  std::vector<Grc2JournalAckV1> recovered_;
  std::size_t recovery_capacity_{};
  Grc2JournalStatusV1 status_{Grc2JournalStatusV1::InvalidConfig};
  Grc2IngressCutV1 last_ingress_{};
  std::uint64_t next_sequence_{1},byte_cut_{},device_{},inode_{};
  std::uint32_t crc_running_{0xffffffffU};
  int descriptor_{-1};
  bool matches_binding(const Grc2RecordV1& record) const noexcept;
  bool monotone_cut(const Grc2IngressCutV1& cut) const noexcept;
  void fail(Grc2JournalStatusV1 status) noexcept;
public:
  Grc2CausalJournalV1(std::filesystem::path path,
      Grc2JournalBindingV1 binding,std::size_t recovery_capacity,
      Grc2JournalOpenModeV1 mode=Grc2JournalOpenModeV1::CreateIfMissing,
      Grc2JournalHooksV1 hooks={},
      std::optional<Grc2JournalWitnessV1> witness=std::nullopt);
  ~Grc2CausalJournalV1();
  Grc2CausalJournalV1(const Grc2CausalJournalV1&)=delete;
  Grc2CausalJournalV1& operator=(const Grc2CausalJournalV1&)=delete;
  [[nodiscard]] bool healthy() const noexcept {
    return status_==Grc2JournalStatusV1::Ready;
  }
  [[nodiscard]] Grc2JournalStatusV1 status() const noexcept { return status_; }
  [[nodiscard]] std::span<const Grc2JournalAckV1> recovered() const noexcept {
    return recovered_;
  }
  [[nodiscard]] std::uint64_t next_sequence() const noexcept {
    return next_sequence_;
  }
  [[nodiscard]] std::optional<Grc2FileIdentityV1> file_identity()
      const noexcept {
    if (!healthy()) return std::nullopt;
    return Grc2FileIdentityV1{device_,inode_};
  }
  [[nodiscard]] std::optional<Grc2JournalAckV1> append(
      const Grc2RecordV1& record) noexcept;
};

} // namespace gtrader::trading_sim

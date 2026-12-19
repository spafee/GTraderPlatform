#pragma once

#include <gtrader/trading_sim/grc2_causal_journal_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace gtrader::trading_sim {

enum class Grc2AnchorOpenModeV1 : std::uint8_t {
  PublishNew,RecoverExisting
};
enum class Grc2AnchorStatusV1 : std::uint8_t {
  Ready,InvalidConfig,Missing,AlreadyExists,WriterBusy,IoError,
  Corrupt,BindingMismatch
};
struct Grc2AnchorHooksV1 {
  std::size_t fail_write_after_bytes{};
  bool fail_data_sync{};
  bool fail_parent_sync{};
  std::size_t fail_witness_write_after_bytes{};
  bool fail_witness_data_sync{};
};

// Independent durable witness for the GRC2 file. The initial frame fixes
// the immutable GRC1 predecessor, source authority and GRC2 file identity.
// A second frame is fsynced for each GRC2 write before the owner publishes
// its ACK. On restart, use witnessed_cut() to open GRC2, then catch_up() any
// complete valid journal suffix before enabling fresh business work.
class Grc2TransitionAnchorV1 {
  std::filesystem::path path_,journal_path_;
  Grc2JournalBindingV1 binding_{};
  Grc2AnchorHooksV1 hooks_{};
  Grc2AnchorStatusV1 status_{Grc2AnchorStatusV1::InvalidConfig};
  Grc2JournalWitnessV1 witness_{};
  std::uint64_t byte_cut_{},recovery_sequence_{};
  int descriptor_{-1};
  // Only the serialized writer extends these references. Every verification
  // re-reads the complete requested prefix, including already decoded bytes.
  std::vector<std::uint8_t> verified_journal_,verified_witnesses_;
  // CRC of exactly verified_journal_. Usable only after a complete byte match.
  runtime::JournalCrc32V1 verified_crc_;
  bool file_matches() const noexcept;
  bool journal_matches(std::uint64_t minimum_size,bool exact) const noexcept;
  bool verify_write(const Grc2JournalAckV1& write) const noexcept;
  bool anchor_matches() const noexcept;
  bool verify_chain(std::span<const Grc2JournalAckV1> recovered={},
                    std::vector<std::uint8_t>* image=nullptr) const noexcept;
  void fail(Grc2AnchorStatusV1 status) noexcept { status_=status; }
public:
  Grc2TransitionAnchorV1(std::filesystem::path path,
      std::filesystem::path journal_path,Grc2JournalBindingV1 binding,
      Grc2AnchorOpenModeV1 mode,
      Grc2FileIdentityV1 new_journal_file={},
      Grc2AnchorHooksV1 hooks={});
  ~Grc2TransitionAnchorV1();
  Grc2TransitionAnchorV1(const Grc2TransitionAnchorV1&)=delete;
  Grc2TransitionAnchorV1& operator=(const Grc2TransitionAnchorV1&)=delete;
  [[nodiscard]] bool healthy() const noexcept {
    return status_==Grc2AnchorStatusV1::Ready;
  }
  [[nodiscard]] Grc2AnchorStatusV1 status() const noexcept { return status_; }
  [[nodiscard]] const std::filesystem::path& journal_path() const noexcept {
    return journal_path_;
  }
  [[nodiscard]] Grc2JournalWitnessV1 witnessed_cut() const noexcept {
    return healthy() ? witness_ : Grc2JournalWitnessV1{};
  }
  // The startup prefix includes complete journal frames caught up after
  // reopening. Normal witness writes and route WAL rotations never advance it.
  [[nodiscard]] std::uint64_t recovery_sequence() const noexcept {
    return recovery_sequence_;
  }
  [[nodiscard]] bool verifies_witnessed_ack(
      const Grc2JournalAckV1& ack) const noexcept;
  [[nodiscard]] bool witness_write(const Grc2JournalAckV1& write) noexcept;
  [[nodiscard]] bool catch_up(
      std::span<const Grc2JournalAckV1> recovered) noexcept;
};

} // namespace gtrader::trading_sim

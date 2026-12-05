#pragma once
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <gtrader/execution/correction_v2.hpp>

#include <array>
#include <filesystem>
#include <optional>
#include <vector>

namespace gtrader::execution {

enum class CorrectionJournalOpenModeV2 : std::uint8_t {
  CreateIfMissing, RecoverExisting,
  // Open an already pinned journal that may have no committed correction yet.
  RecoverPrepared
};

struct CorrectionFileIdentityV2 {
  std::uint64_t device{};
  std::uint64_t inode{};
};

// Local append-only GTC2 correction journal. A successful commit means its
// frame was fsynced; business application is a separate acknowledgment.
class DurableCorrectionJournalV2 : private runtime::ForkBoundOwnerV1 {
  std::filesystem::path path_;
  int descriptor_{-1};
  bool healthy_{};
  std::optional<CorrectionFileIdentityV2> expected_file_;
  std::vector<ExecutionCorrectionV2> records_;

public:
  explicit DurableCorrectionJournalV2(
      std::filesystem::path path,
      CorrectionJournalOpenModeV2 mode=
          CorrectionJournalOpenModeV2::CreateIfMissing,
      std::optional<CorrectionFileIdentityV2> expected_file=std::nullopt);
  ~DurableCorrectionJournalV2();
  DurableCorrectionJournalV2(const DurableCorrectionJournalV2&)=delete;
  DurableCorrectionJournalV2& operator=(const DurableCorrectionJournalV2&)=delete;

  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] bool path_identity_matches() const noexcept;
  // Device, inode, and observed byte position; not business application.
  [[nodiscard]] std::optional<std::array<std::uint64_t,3>> journal_position()
      const noexcept;
  // Promotes a surviving complete frame only after fsync and exact disk
  // comparison with the recovered in-memory record set. A requested
  // historical cut must end on a frame boundary and contain this event.
  [[nodiscard]] std::optional<std::array<std::uint64_t,3>>
  validated_durable_cut(const ExecutionCorrectionV2& event,
      std::optional<std::array<std::uint64_t,3>> expected_cut=std::nullopt)
      const;
  // Exact device, inode, size and CRC32 of the validated correction prefix.
  [[nodiscard]] std::optional<std::array<std::uint64_t,4>>
  validated_durable_fingerprint(const ExecutionCorrectionV2& event,
      std::optional<std::array<std::uint64_t,3>> expected_cut=std::nullopt) const;
  [[nodiscard]] std::optional<CorrectionFileIdentityV2> file_identity()
      const noexcept;
  [[nodiscard]] bool matches_file_identity(
      CorrectionFileIdentityV2 expected) const noexcept;
  [[nodiscard]] const std::vector<ExecutionCorrectionV2>& records()
      const noexcept { return records_; }
  [[nodiscard]] CorrectionStatusV2 commit(const ExecutionCorrectionV2& event);
  [[nodiscard]] CorrectionStatusV2 replay_into(
      ExecutionCorrectionLedgerV2& ledger) const;
};

} // namespace gtrader::execution

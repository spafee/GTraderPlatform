#pragma once

#include <gtrader/execution/correction_v2.hpp>

#include <filesystem>
#include <vector>

namespace gtrader::execution {

enum class CorrectionJournalOpenModeV2 : std::uint8_t {
  CreateIfMissing, RecoverExisting
};

// Local append-only GTC2 correction journal. A successful commit means its
// frame was fsynced; business application is a separate acknowledgment.
class DurableCorrectionJournalV2 {
  std::filesystem::path path_;
  int descriptor_{-1};
  bool healthy_{};
  std::vector<ExecutionCorrectionV2> records_;

public:
  explicit DurableCorrectionJournalV2(
      std::filesystem::path path,
      CorrectionJournalOpenModeV2 mode=
          CorrectionJournalOpenModeV2::CreateIfMissing);
  ~DurableCorrectionJournalV2();
  DurableCorrectionJournalV2(const DurableCorrectionJournalV2&)=delete;
  DurableCorrectionJournalV2& operator=(const DurableCorrectionJournalV2&)=delete;

  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] bool path_identity_matches() const noexcept;
  [[nodiscard]] const std::vector<ExecutionCorrectionV2>& records()
      const noexcept { return records_; }
  [[nodiscard]] CorrectionStatusV2 commit(const ExecutionCorrectionV2& event);
  [[nodiscard]] CorrectionStatusV2 replay_into(
      ExecutionCorrectionLedgerV2& ledger) const;
};

} // namespace gtrader::execution

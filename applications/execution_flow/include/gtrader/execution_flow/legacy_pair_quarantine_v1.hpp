#pragma once

#include <gtrader/execution_flow/durable_pair_recovery.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace gtrader::execution_flow {

enum class LegacyPairQuarantineStatusV1 : std::uint8_t {
  Appended, Replay, InvalidLegacyPair, IdentityChanged, IoError, Corrupt
};

enum class LegacyPairDispositionV1 : std::uint8_t {
  NeedsReconciliation
};

struct LegacyPairQuarantineEntryV1 {
  std::filesystem::path original_path;
  std::uint64_t device{};
  std::uint64_t inode{};
  std::uint64_t byte_size{};
  std::uint32_t crc32{};
  std::uint16_t pair_version{};
  LegacyPairDispositionV1 disposition{
      LegacyPairDispositionV1::NeedsReconciliation};
};

struct LegacyPairQuarantineFileCutV1 {
  std::uint64_t device{},inode{},byte_size{};
  std::uint32_t crc32{};
  std::int64_t mtime_seconds{},mtime_nanoseconds{};
  std::int64_t ctime_seconds{},ctime_nanoseconds{};
  bool operator==(const LegacyPairQuarantineFileCutV1&) const = default;
};

// Read-only validated view of an existing LPQ1 inventory. It never creates
// or modifies the inventory and holds a shared nonblocking writer lock.
class LegacyPairQuarantineReaderV1 {
  std::filesystem::path path_;
  int descriptor_{-1};
  bool healthy_{};
  std::optional<LegacyPairQuarantineFileCutV1> file_cut_;
  std::vector<LegacyPairQuarantineEntryV1> entries_;

  void recover();

public:
  explicit LegacyPairQuarantineReaderV1(std::filesystem::path path);
  ~LegacyPairQuarantineReaderV1();
  LegacyPairQuarantineReaderV1(const LegacyPairQuarantineReaderV1&)=delete;
  LegacyPairQuarantineReaderV1& operator=(
      const LegacyPairQuarantineReaderV1&)=delete;

  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
  [[nodiscard]] const std::vector<LegacyPairQuarantineEntryV1>& entries()
      const noexcept { return entries_; }
  [[nodiscard]] const std::optional<LegacyPairQuarantineFileCutV1>&
  file_cut() const noexcept { return file_cut_; }
  [[nodiscard]] bool still_valid() const;
};

// Append-only disposition inventory for GTB V1/V2. Every record is a
// blocker-only NeedsReconciliation disposition bound to the exact source
// identity. It never upgrades a legacy pair or applies OMS.
class LegacyPairQuarantineV1 {
  std::filesystem::path path_;
  int descriptor_{-1};
  bool healthy_{};
  std::function<void()> after_append_sync_for_test_;
  std::function<void()> before_decision_for_test_;
  std::vector<LegacyPairQuarantineEntryV1> entries_;

  void recover();

public:
  explicit LegacyPairQuarantineV1(
      std::filesystem::path path,
      std::function<void()> after_append_sync_for_test={},
      std::function<void()> before_decision_for_test={});
  ~LegacyPairQuarantineV1();
  LegacyPairQuarantineV1(const LegacyPairQuarantineV1&)=delete;
  LegacyPairQuarantineV1& operator=(const LegacyPairQuarantineV1&)=delete;

  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] const std::vector<LegacyPairQuarantineEntryV1>& entries()
      const noexcept { return entries_; }
  [[nodiscard]] LegacyPairQuarantineStatusV1 quarantine(
      const std::filesystem::path& legacy_pair_path);
};

} // namespace gtrader::execution_flow

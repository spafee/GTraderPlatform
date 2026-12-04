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

struct LegacyPairQuarantineEntryV1 {
  std::filesystem::path original_path;
  std::uint64_t device{};
  std::uint64_t inode{};
  std::uint64_t byte_size{};
  std::uint32_t crc32{};
};

// Append-only operator-reconciliation inventory for GTB V1/V2. This records
// provenance that is missing; it never upgrades a legacy pair or applies OMS.
class LegacyPairQuarantineV1 {
  std::filesystem::path path_;
  int descriptor_{-1};
  bool healthy_{};
  std::function<void()> after_append_sync_for_test_;
  std::vector<LegacyPairQuarantineEntryV1> entries_;

  void recover();

public:
  explicit LegacyPairQuarantineV1(
      std::filesystem::path path,
      std::function<void()> after_append_sync_for_test={});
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

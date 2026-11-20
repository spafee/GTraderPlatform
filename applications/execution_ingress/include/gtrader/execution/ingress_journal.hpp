#pragma once

#include <gtrader/execution/fact_ledger.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>

namespace gtrader::execution {

struct IngressStreamV1 {
  std::uint64_t tenant_id{};
  std::uint64_t producer_id{};
  std::uint64_t partition_key{};
  std::uint64_t epoch{};
};

enum class AckLevel : std::uint8_t {
  TransportAccepted,
  DurableCommitted,
  BusinessApplied
};

enum class IngressAppendStatus : std::uint8_t {
  DurableCommitted,
  Replay,
  Invalid,
  OutOfOrder,
  SequenceGap,
  BusinessPending,
  BusinessApplied,
  IdentityConflict,
  ExecutionConflict,
  IoError,
  CorruptJournal,
  UnsupportedVersion,
  NotHealthy
};

enum class JournalRecoveryStatus : std::uint8_t {
  Ready,
  RecoveredTornTail,
  IoError,
  CorruptJournal,
  UnsupportedVersion,
  BusinessConflict
};

struct IngressAppendResult {
  IngressAppendStatus status{IngressAppendStatus::NotHealthy};
  AckLevel ack{AckLevel::TransportAccepted};
  AppendStatus business_status{AppendStatus::Invalid};
};

// Single-writer durable ingress prototype. Calls must be externally serialized.
// The V1 WAL format is explicit and independent of the C++ object layout.
class ExecutionIngressJournal {
  std::filesystem::path path_;
  IngressStreamV1 stream_;
  int descriptor_{-1};
  bool healthy_{};
  std::uint64_t last_durable_sequence_{};
  JournalRecoveryStatus recovery_status_{JournalRecoveryStatus::IoError};
  ExecutionFactLedger ledger_;
  std::optional<TradeReportV1> pending_;

  void recover();
  void fail(JournalRecoveryStatus status) noexcept;

public:
  ExecutionIngressJournal(std::filesystem::path path, IngressStreamV1 stream);
  ~ExecutionIngressJournal();

  ExecutionIngressJournal(const ExecutionIngressJournal&) = delete;
  ExecutionIngressJournal& operator=(const ExecutionIngressJournal&) = delete;
  ExecutionIngressJournal(ExecutionIngressJournal&&) = delete;
  ExecutionIngressJournal& operator=(ExecutionIngressJournal&&) = delete;

  [[nodiscard]] IngressAppendResult append(const TradeReportV1& report);
  [[nodiscard]] IngressAppendResult commit_durable(const TradeReportV1& report);
  [[nodiscard]] IngressAppendResult apply_committed();
  [[nodiscard]] std::uint64_t last_durable_sequence() const noexcept;
  [[nodiscard]] const ExecutionFactLedger& ledger() const noexcept;
  [[nodiscard]] bool healthy() const noexcept;
  [[nodiscard]] JournalRecoveryStatus recovery_status() const noexcept;
};

} // namespace gtrader::execution

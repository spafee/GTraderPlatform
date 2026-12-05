#pragma once
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <gtrader/execution/durable_correction_journal_v2.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>

#include <cstdint>
#include <array>
#include <filesystem>
#include <optional>

namespace gtrader::execution_flow {

struct CorrectionBindingV2 {
  execution::ExecutionTargetKeyV2 target{};
  execution::SourceEventKeyV2 original_source{};
  execution::SourceEventKeyV2 correction_source{};
  std::uint64_t correction_id{};
  std::uint64_t oms_command_id{};
  execution::CorrectionFileIdentityV2 correction_file{};
  bool operator==(const CorrectionBindingV2& other) const {
    return target.tie()==other.target.tie() &&
           original_source.tie()==other.original_source.tie() &&
           correction_source.tie()==other.correction_source.tie() &&
           correction_id==other.correction_id &&
           oms_command_id==other.oms_command_id &&
           correction_file.device==other.correction_file.device &&
           correction_file.inode==other.correction_file.inode;
  }
};

// Bind a logical correction to the currently open named GTC2 descriptor.
[[nodiscard]] std::optional<CorrectionBindingV2> bind_correction_file(
    CorrectionBindingV2 logical,
    const execution::DurableCorrectionJournalV2& corrections);

enum class CorrectionRecoveryStatusV2 : std::uint8_t {
  Ready, WriterBusy, IoError, CorruptJournal, MissingBinding, BindingMismatch
};
enum class CorrectionFlowStatusV2 : std::uint8_t {
  Applied, Replay, Pending, Mismatch, OmsRejected, OmsRecoveryRequired,
  CheckpointIoError
};

// Offline single-correction binding. Register before the correction is
// accepted; never acknowledge consumption before the OMS command and marker
// are both durable. Raw source sequence authority remains with Ingress.
class DurableCorrectionRecoveryV2 : private runtime::ForkBoundOwnerV1 {
  std::filesystem::path path_;
  int descriptor_{-1};
  bool healthy_{};
  bool checkpointed_{};
  CorrectionRecoveryStatusV2 status_{CorrectionRecoveryStatusV2::IoError};
  CorrectionBindingV2 binding_{};

  void fail(CorrectionRecoveryStatusV2 status) noexcept;
  void recover(std::optional<CorrectionBindingV2> requested);
  [[nodiscard]] std::optional<std::array<std::uint64_t,4>>
      observed_journal_fingerprint() const;

public:
  explicit DurableCorrectionRecoveryV2(
      std::filesystem::path path,
      std::optional<CorrectionBindingV2> requested=std::nullopt);
  ~DurableCorrectionRecoveryV2();
  DurableCorrectionRecoveryV2(const DurableCorrectionRecoveryV2&)=delete;
  DurableCorrectionRecoveryV2& operator=(const DurableCorrectionRecoveryV2&)=delete;

  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] bool checkpointed() const noexcept { return checkpointed_; }
  [[nodiscard]] bool path_identity_matches() const noexcept;
  // Device, inode, and observed byte position; checkpointed() is separate.
  [[nodiscard]] std::optional<std::array<std::uint64_t,3>> journal_position()
      const noexcept;
  // Fsync and check the binding and any completed marker against disk.
  [[nodiscard]] std::optional<std::array<std::uint64_t,4>>
      validated_journal_fingerprint() const;
  // Confirm the recovered binding and checkpoint frames still match disk.
  [[nodiscard]] std::optional<std::array<std::uint64_t,3>>
  validated_checkpoint_cut() const;
  // Exact device, inode, size and CRC32 of the verified recovery checkpoint.
  [[nodiscard]] std::optional<std::array<std::uint64_t,4>>
  validated_checkpoint_fingerprint() const;
  [[nodiscard]] CorrectionRecoveryStatusV2 recovery_status() const noexcept {
    return status_;
  }
  [[nodiscard]] const CorrectionBindingV2& binding() const noexcept {
    return binding_;
  }
  [[nodiscard]] CorrectionFlowStatusV2 reconcile(
      const execution::ExecutionIngressJournal& ingress,
      const execution::DurableCorrectionJournalV2& corrections,
      oms::DurableReservationLedger& oms);
  [[nodiscard]] CorrectionFlowStatusV2 reconcile(
      const execution::ExecutionIngressJournal& original_ingress,
      const execution::ExecutionIngressJournal& correction_ingress,
      const execution::DurableCorrectionJournalV2& corrections,
      oms::DurableReservationLedger& oms);
};

} // namespace gtrader::execution_flow

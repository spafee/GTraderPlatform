#pragma once

#include <gtrader/strategy_sim/durable_rollout_policy_v1.hpp>
#include <gtrader/contracts/execution_v1.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace gtrader::strategy_sim {

struct StrategyIntentConfigV1;
class TrustedDurableQuoteRecordReceiptV1;
class RecoveredQuoteHistoryViewV1;

struct PluginDecisionBindingV1 {
  RolloutScopeV1 scope;
  std::filesystem::path qd_path;
  std::uint64_t qd_device{},qd_inode{};
  std::array<std::uint8_t,276> qd_header{};
  std::filesystem::path approval_path;
  RolloutConfirmationCutV1 approval;
  ArtifactSha256V1 artifact{};
  bool operator==(const PluginDecisionBindingV1&) const = default;
};
struct PluginDecisionRecoveryApprovalV1 {
  std::filesystem::path approval_path;
  RolloutConfirmationCutV1 cut;
};
struct PluginDecisionOutcomeV1 {
  std::uint64_t qd_index{};
  std::uint32_t qd_frame_crc{};
  std::uint64_t quote_sequence{},evaluation_time_ns{},rollout_generation{};
  bool signal{};
  std::optional<contracts::ExecutionIntentV1> intent;
};
enum class PluginDecisionOpenModeV1 : std::uint8_t { CreateNew,RecoverExisting };
enum class PluginDecisionStatusV1 : std::uint8_t {
  Ready,Missing,Corrupt,WriterBusy,IoError
};
enum class PluginDecisionAppendV1 : std::uint8_t {
  Applied,Replay,Conflict,Unavailable
};

// Live GQP1 prefix observation only. Downstream route authority also requires
// independent QD1 semantic replay, approval and economic-admission checks.
class TrustedPromotedDecisionReceiptV1 {
  struct Proof;
  std::shared_ptr<const Proof> proof_;
  explicit TrustedPromotedDecisionReceiptV1(std::shared_ptr<const Proof> proof)
      :proof_(std::move(proof)) {}
  friend class DurablePluginDecisionV1;
public:
  [[nodiscard]] bool matches_candidate(std::uint64_t index,
      const contracts::ExecutionIntentV1& intent) const noexcept;
  [[nodiscard]] std::size_t prefix_size() const noexcept;
  // Compact equality witness. It is not a cryptographic signature and cannot
  // replace exact QD1/GQP1 byte verification at route admission.
  [[nodiscard]] std::uint64_t fingerprint() const noexcept;
};

class RecoveredPluginDecisionHistoryProofV1 {
  struct Proof;
  std::shared_ptr<const Proof> proof_;
  explicit RecoveredPluginDecisionHistoryProofV1(std::shared_ptr<const Proof> proof)
      :proof_(std::move(proof)) {}
  friend class DurablePluginDecisionV1;
public:
  [[nodiscard]] std::size_t prefix_size() const noexcept;
  [[nodiscard]] bool writer_active() const noexcept;
};

class RecoveredPluginDecisionHistoryViewV1 {
  PluginDecisionBindingV1 binding_;
  std::filesystem::path path_;
  std::uint64_t device_{},inode_{};
  std::map<std::uint64_t,PluginDecisionOutcomeV1> outcomes_;
  std::map<std::uint64_t,std::uint64_t> fingerprints_;
  RecoveredPluginDecisionHistoryViewV1(PluginDecisionBindingV1 binding,
      std::filesystem::path path,std::uint64_t device,std::uint64_t inode,
      std::map<std::uint64_t,PluginDecisionOutcomeV1> outcomes,
      std::map<std::uint64_t,std::uint64_t> fingerprints)
      :binding_(std::move(binding)),path_(std::move(path)),device_(device),
       inode_(inode),outcomes_(std::move(outcomes)),
       fingerprints_(std::move(fingerprints)) {}
  friend class DurablePluginDecisionV1;
public:
  [[nodiscard]] const PluginDecisionBindingV1& binding() const noexcept {
    return binding_;
  }
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
  [[nodiscard]] std::uint64_t device() const noexcept { return device_; }
  [[nodiscard]] std::uint64_t inode() const noexcept { return inode_; }
  [[nodiscard]] std::optional<PluginDecisionOutcomeV1> outcome(
      std::uint64_t qd_index) const;
  [[nodiscard]] std::optional<std::uint64_t> fingerprint(
      std::uint64_t qd_index) const;
};

// Local, single-writer, offline outcome evidence. This does not grant route
// authority or prove execution semantics.
class DurablePluginDecisionV1 {
  std::filesystem::path path_;
  PluginDecisionBindingV1 binding_;
  std::optional<PluginDecisionRecoveryApprovalV1> recovery_approval_;
  int descriptor_{-1};
  int owner_pid_{};
  std::uint64_t device_{},inode_{};
  std::vector<std::uint8_t> bytes_;
  std::map<std::uint64_t,PluginDecisionOutcomeV1> records_;
  std::set<std::uint64_t> live_indices_;
  std::size_t recovered_bytes_{};
  std::shared_ptr<std::atomic<bool>> writer_active_{
      std::make_shared<std::atomic<bool>>(true)};
  PluginDecisionStatusV1 status_{PluginDecisionStatusV1::IoError};
  [[nodiscard]] bool file_matches() const;
  [[nodiscard]] bool bytes_match() const;
public:
  DurablePluginDecisionV1(std::filesystem::path path,
      PluginDecisionBindingV1 binding,PluginDecisionOpenModeV1 mode,
      std::optional<PluginDecisionRecoveryApprovalV1> recovery_approval={});
  [[nodiscard]] static std::optional<PluginDecisionBindingV1>
  recover_historical_binding(const std::filesystem::path& path,
      const RolloutScopeV1& scope,const std::filesystem::path& qd_path,
      const PluginDecisionRecoveryApprovalV1& current);
  ~DurablePluginDecisionV1();
  DurablePluginDecisionV1(const DurablePluginDecisionV1&)=delete;
  DurablePluginDecisionV1& operator=(const DurablePluginDecisionV1&)=delete;
  [[nodiscard]] PluginDecisionStatusV1 status() const noexcept { return status_; }
  [[nodiscard]] PluginDecisionAppendV1 append(const PluginDecisionOutcomeV1& outcome);
  [[nodiscard]] std::optional<PluginDecisionOutcomeV1> record(std::uint64_t index) const;
  [[nodiscard]] std::optional<TrustedPromotedDecisionReceiptV1>
  mint_candidate_receipt(std::uint64_t index,std::size_t max_prefix_bytes) const;
  [[nodiscard]] static std::optional<PluginDecisionOutcomeV1>
  read_candidate_prefix(const std::filesystem::path& path,
      const PluginDecisionBindingV1& binding,
      const TrustedPromotedDecisionReceiptV1& trusted);
  [[nodiscard]] std::optional<RecoveredPluginDecisionHistoryProofV1>
  recovered_history_proof(std::size_t max_prefix_bytes) const;
  [[nodiscard]] static std::optional<RecoveredPluginDecisionHistoryViewV1>
  read_recovered_history_prefix(const std::filesystem::path& path,
      const PluginDecisionBindingV1& binding,
      const RecoveredPluginDecisionHistoryProofV1& trusted);
};

// Verify both independently acknowledged prefixes and replay the built-in QD1
// decision before accepting the promoted logical candidate. Route admission
// must repeat this read at each Ready/Claim boundary.
[[nodiscard]] std::optional<PluginDecisionOutcomeV1>
read_promoted_candidate_pair_v1(
    const std::filesystem::path& promotion_path,
    const PluginDecisionBindingV1& binding,
    const StrategyIntentConfigV1& config,
    const std::filesystem::path& reference_path,
    const TrustedPromotedDecisionReceiptV1& promoted,
    const TrustedDurableQuoteRecordReceiptV1& raw);

// Correlate two already verified, frozen recovery views. This is historical
// evidence only; the caller must freshly reread both prefixes at an economic
// admission boundary and cannot use this result to claim a new route.
[[nodiscard]] std::optional<PluginDecisionOutcomeV1>
read_recovered_promoted_pair_v1(
    const RecoveredQuoteHistoryViewV1& raw,
    const RecoveredPluginDecisionHistoryViewV1& promoted,
    const StrategyIntentConfigV1& config,std::uint64_t qd_index);

} // namespace gtrader::strategy_sim

#pragma once

#include <gtrader/strategy_sim/common_plugin_decision_format_v1.hpp>
#include <gtrader/strategy_sim/common_quote_signal_plugin_v1.hpp>
#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>

#include <map>
#include <atomic>
#include <functional>
#include <memory>
#include <set>
#include <vector>

namespace gtrader::strategy_sim {

enum class CommonPluginDecisionOpenModeV1 : std::uint8_t {
  CreateNew,RecoverExisting
};
enum class CommonPluginDecisionStatusV1 : std::uint8_t {
  Ready,Missing,Corrupt,WriterBusy,IoError
};
enum class CommonPluginDecisionAppendV1 : std::uint8_t {
  Applied,Replay,Conflict,Unavailable
};

class TrustedCommonPluginDecisionReceiptV1 {
  struct Proof;
  std::shared_ptr<const Proof> proof_;
  explicit TrustedCommonPluginDecisionReceiptV1(std::shared_ptr<const Proof> proof)
      :proof_(std::move(proof)) {}
  friend class DurableCommonPluginDecisionV1;
public:
  [[nodiscard]] std::size_t prefix_size() const noexcept;
  [[nodiscard]] std::uint64_t fingerprint() const noexcept;
  [[nodiscard]] bool matches_candidate(std::uint64_t qd_index,
      const contracts::ExecutionIntentV1& intent) const noexcept;
};

class RecoveredCommonPluginDecisionHistoryProofV1 {
  struct Proof;
  std::shared_ptr<const Proof> proof_;
  explicit RecoveredCommonPluginDecisionHistoryProofV1(
      std::shared_ptr<const Proof> proof):proof_(std::move(proof)) {}
  friend class DurableCommonPluginDecisionV1;
public:
  [[nodiscard]] std::size_t prefix_size() const noexcept;
  [[nodiscard]] bool writer_active() const noexcept;
};

class RecoveredCommonPluginDecisionHistoryViewV1 {
  CommonPluginDecisionHeaderV1 header_;
  std::filesystem::path path_;
  std::uint64_t device_{},inode_{};
  std::map<std::uint64_t,CommonPluginDecisionOutcomeV1> outcomes_;
  std::map<std::uint64_t,std::uint64_t> fingerprints_;
  RecoveredCommonPluginDecisionHistoryViewV1(
      CommonPluginDecisionHeaderV1 header,std::filesystem::path path,
      std::uint64_t device,std::uint64_t inode,
      std::map<std::uint64_t,CommonPluginDecisionOutcomeV1> outcomes,
      std::map<std::uint64_t,std::uint64_t> fingerprints)
      :header_(std::move(header)),path_(std::move(path)),device_(device),
       inode_(inode),outcomes_(std::move(outcomes)),
       fingerprints_(std::move(fingerprints)) {}
  friend class DurableCommonPluginDecisionV1;
public:
  [[nodiscard]] const CommonPluginDecisionHeaderV1& header() const noexcept {
    return header_;
  }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] std::uint64_t device() const noexcept { return device_; }
  [[nodiscard]] std::uint64_t inode() const noexcept { return inode_; }
  [[nodiscard]] std::optional<CommonPluginDecisionOutcomeV1> outcome(
      std::uint64_t qd_index) const;
  [[nodiscard]] std::optional<std::uint64_t> fingerprint(
      std::uint64_t qd_index) const;
};

// A local Strategy-owned GQP2 writer. A record alone is historical evidence;
// economic admission must reread the exact QD1/GQP2 pair and GPA2 chain.
class DurableCommonPluginDecisionV1 {
  std::filesystem::path path_,reference_path_;
  CommonPluginDecisionHeaderV1 header_;
  StrategyIntentConfigV1 config_;
  std::vector<std::filesystem::path> approval_paths_;
  int descriptor_{-1};
  int owner_pid_{};
  std::uint64_t device_{},inode_{};
  std::vector<std::uint8_t> bytes_;
  std::map<std::uint64_t,CommonPluginDecisionOutcomeV1> records_;
  std::set<std::uint64_t> live_indices_;
  std::size_t recovered_bytes_{};
  std::shared_ptr<std::atomic<bool>> writer_active_{
      std::make_shared<std::atomic<bool>>(true)};
  const bool uses_native_io_;
  std::function<int(int)> sync_;
  std::function<bool(const std::filesystem::path&)> parent_sync_;
  std::function<bool(int,const std::uint8_t*,std::size_t)> write_;
  CommonPluginDecisionStatusV1 status_{CommonPluginDecisionStatusV1::IoError};
  [[nodiscard]] bool sources_match() const;
  [[nodiscard]] bool bytes_match() const;
public:
  DurableCommonPluginDecisionV1(std::filesystem::path path,
      CommonPluginDecisionHeaderV1 header,StrategyIntentConfigV1 config,
      std::filesystem::path reference_path,
      std::vector<std::filesystem::path> approval_paths,
      CommonPluginDecisionOpenModeV1 mode,
      std::function<int(int)> sync={},
      std::function<bool(const std::filesystem::path&)> parent_sync={},
      std::function<bool(int,const std::uint8_t*,std::size_t)> write={});
  ~DurableCommonPluginDecisionV1();
  DurableCommonPluginDecisionV1(const DurableCommonPluginDecisionV1&)=delete;
  DurableCommonPluginDecisionV1& operator=(
      const DurableCommonPluginDecisionV1&)=delete;
  [[nodiscard]] CommonPluginDecisionStatusV1 status() const noexcept {
    return status_;
  }
  [[nodiscard]] CommonPluginDecisionAppendV1 append(
      const TrustedDurableQuoteRecordReceiptV1& raw,
      const CommonQuoteSignalEvidenceV1& evidence);
  [[nodiscard]] std::optional<CommonPluginDecisionOutcomeV1> record(
      std::uint64_t qd_index) const;
  [[nodiscard]] std::optional<TrustedCommonPluginDecisionReceiptV1>
  mint_candidate_receipt(std::uint64_t qd_index,
      std::size_t max_prefix_bytes) const;
  [[nodiscard]] std::optional<RecoveredCommonPluginDecisionHistoryProofV1>
  recovered_history_proof(std::size_t max_prefix_bytes) const;
  [[nodiscard]] static std::optional<RecoveredCommonPluginDecisionHistoryViewV1>
  read_recovered_history_prefix(const std::filesystem::path& path,
      const CommonPluginDecisionHeaderV1& header,
      const StrategyIntentConfigV1& config,
      std::span<const std::filesystem::path> approval_paths,
      const RecoveredCommonPluginDecisionHistoryProofV1& trusted);
  [[nodiscard]] static std::optional<CommonPluginDecisionOutcomeV1>
  read_candidate_prefix(const std::filesystem::path& path,
      const CommonPluginDecisionHeaderV1& header,
      const StrategyIntentConfigV1& config,
      const std::filesystem::path& reference_path,
      std::span<const std::filesystem::path> approval_paths,
      const TrustedCommonPluginDecisionReceiptV1& trusted,
      const TrustedDurableQuoteRecordReceiptV1& raw);
};

} // namespace gtrader::strategy_sim

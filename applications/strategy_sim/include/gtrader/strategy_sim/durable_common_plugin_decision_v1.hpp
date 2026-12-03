#pragma once

#include <gtrader/strategy_sim/common_plugin_decision_format_v1.hpp>
#include <gtrader/strategy_sim/common_quote_signal_plugin_v1.hpp>
#include <gtrader/strategy_sim/durable_quote_decision_v1.hpp>

#include <map>
#include <memory>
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
  CommonPluginDecisionStatusV1 status_{CommonPluginDecisionStatusV1::IoError};
  [[nodiscard]] bool sources_match() const;
  [[nodiscard]] bool bytes_match() const;
public:
  DurableCommonPluginDecisionV1(std::filesystem::path path,
      CommonPluginDecisionHeaderV1 header,StrategyIntentConfigV1 config,
      std::filesystem::path reference_path,
      std::vector<std::filesystem::path> approval_paths,
      CommonPluginDecisionOpenModeV1 mode);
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
};

} // namespace gtrader::strategy_sim

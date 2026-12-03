#pragma once

#include <gtrader/strategy_sim/durable_rollout_policy_v1.hpp>
#include <gtrader/contracts/execution_v1.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <vector>

namespace gtrader::strategy_sim {

struct PluginDecisionBindingV1 {
  RolloutScopeV1 scope;
  std::filesystem::path qd_path;
  std::uint64_t qd_device{},qd_inode{};
  std::array<std::uint8_t,276> qd_header{};
  std::filesystem::path approval_path;
  RolloutConfirmationCutV1 approval;
  ArtifactSha256V1 artifact{};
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

// Local, single-writer, offline outcome evidence. This does not grant route
// authority or prove execution semantics.
class DurablePluginDecisionV1 {
  std::filesystem::path path_;
  PluginDecisionBindingV1 binding_;
  int descriptor_{-1};
  int owner_pid_{};
  std::uint64_t device_{},inode_{};
  std::vector<std::uint8_t> bytes_;
  std::map<std::uint64_t,PluginDecisionOutcomeV1> records_;
  PluginDecisionStatusV1 status_{PluginDecisionStatusV1::IoError};
  [[nodiscard]] bool file_matches() const;
  [[nodiscard]] bool bytes_match() const;
public:
  DurablePluginDecisionV1(std::filesystem::path path,
      PluginDecisionBindingV1 binding,PluginDecisionOpenModeV1 mode);
  ~DurablePluginDecisionV1();
  DurablePluginDecisionV1(const DurablePluginDecisionV1&)=delete;
  DurablePluginDecisionV1& operator=(const DurablePluginDecisionV1&)=delete;
  [[nodiscard]] PluginDecisionStatusV1 status() const noexcept { return status_; }
  [[nodiscard]] PluginDecisionAppendV1 append(const PluginDecisionOutcomeV1& outcome);
  [[nodiscard]] std::optional<PluginDecisionOutcomeV1> record(std::uint64_t index) const;
};

} // namespace gtrader::strategy_sim

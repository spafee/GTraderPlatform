#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace gtrader::strategy_sim {

// Exact QD source and instrument identity. No account or execution authority.
struct RolloutScopeV1 {
  std::uint64_t tenant{},feed{},partition{},epoch{},venue{},instrument{};
  bool operator==(const RolloutScopeV1&) const = default;
};
struct RolloutCohortV1 {
  std::uint64_t first_sequence{},last_sequence{},every_nth{};
  bool operator==(const RolloutCohortV1&) const = default;
};
using ArtifactSha256V1=std::array<std::uint8_t,32>;
enum class RolloutStageV1 : std::uint64_t {
  Builtin=0,Shadow=1,OfflineCanaryVetoOnly=2,BuiltinRollback=3
};
struct RolloutPolicyV1 {
  std::uint64_t generation{},effective_sequence{};
  RolloutStageV1 stage{RolloutStageV1::Builtin};
  RolloutCohortV1 cohort{};
  ArtifactSha256V1 expected_artifact_sha256{};
  bool operator==(const RolloutPolicyV1&) const = default;
};
[[nodiscard]] bool cohort_selects(const RolloutPolicyV1& policy,
    std::uint64_t quote_sequence) noexcept;

enum class RolloutLedgerOpenModeV1 : std::uint8_t { CreateNew,RecoverExisting };
enum class RolloutLedgerStatusV1 : std::uint8_t {
  Ready,HistoryOnly,Unacknowledged,Missing,WriterBusy,Corrupt,Capacity,IoError
};

// Storage-only policy history. The caller must separately persist and supply
// confirmed_generation; this file cannot certify its own external ACK.
// Single writer, not a hot-path interface. No plugin is loaded here.
class DurableRolloutPolicyV1 {
  std::filesystem::path path_;
  RolloutScopeV1 scope_;
  int descriptor_{-1},owner_pid_{};
  std::size_t max_frames_{};
  RolloutLedgerStatusV1 status_{RolloutLedgerStatusV1::IoError};
  std::optional<std::uint64_t> confirmed_generation_;
  std::vector<RolloutPolicyV1> history_;
  std::vector<std::uint8_t> bytes_;
  std::function<int(int)> sync_;
  [[nodiscard]] bool path_identity_matches() const noexcept;
  [[nodiscard]] bool bytes_match() const;
  void recover(std::optional<std::uint64_t> confirmed_generation);
public:
  DurableRolloutPolicyV1(std::filesystem::path path,RolloutScopeV1 scope,
      RolloutLedgerOpenModeV1 mode,
      std::optional<std::uint64_t> confirmed_generation=std::nullopt,
      std::size_t max_frames=4096,std::function<int(int)> sync={});
  ~DurableRolloutPolicyV1();
  DurableRolloutPolicyV1(const DurableRolloutPolicyV1&)=delete;
  DurableRolloutPolicyV1& operator=(const DurableRolloutPolicyV1&)=delete;
  [[nodiscard]] RolloutLedgerStatusV1 status() const noexcept { return status_; }
  [[nodiscard]] bool append(const RolloutPolicyV1& policy);
  // Caller asserts that this generation was durably confirmed elsewhere.
  [[nodiscard]] bool attach_confirmed_generation(std::uint64_t generation);
  [[nodiscard]] std::optional<RolloutPolicyV1> policy_for(
      std::uint64_t quote_sequence) const;
};

} // namespace gtrader::strategy_sim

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
  Builtin=0,Shadow=1,OfflineCanaryVetoOnly=2,BuiltinRollback=3,
  OfflinePromoted=4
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

// Exact local evidence the caller persists in its separate approval record.
struct RolloutConfirmationCutV1 {
  std::filesystem::path path;
  std::uint64_t device{},inode{},generation{};
  std::vector<std::uint8_t> prefix;
  bool operator==(const RolloutConfirmationCutV1&) const = default;
};

// Storage-only policy history. A separate caller approval binds a verified
// cut. Single writer. Every operation runs outside the owner hot path.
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
  [[nodiscard]] bool matches_confirmation(
      const RolloutConfirmationCutV1& confirmed) const;
  void recover(const std::optional<RolloutConfirmationCutV1>& confirmed);
public:
  DurableRolloutPolicyV1(std::filesystem::path path,RolloutScopeV1 scope,
      RolloutLedgerOpenModeV1 mode,
      std::optional<RolloutConfirmationCutV1> confirmed=std::nullopt,
      std::size_t max_frames=4096,std::function<int(int)> sync={});
  ~DurableRolloutPolicyV1();
  DurableRolloutPolicyV1(const DurableRolloutPolicyV1&)=delete;
  DurableRolloutPolicyV1& operator=(const DurableRolloutPolicyV1&)=delete;
  [[nodiscard]] RolloutLedgerStatusV1 status() const noexcept { return status_; }
  [[nodiscard]] bool append(const RolloutPolicyV1& policy);
  // A verified proposal for the caller's separate approval record.
  [[nodiscard]] std::optional<RolloutConfirmationCutV1> confirmation_cut() const;
  [[nodiscard]] bool attach_confirmed_cut(const RolloutConfirmationCutV1& confirmed);
  // Workers can verify retained approval bytes while Strategy holds the lock.
  [[nodiscard]] static bool verifies_cut(const RolloutConfirmationCutV1& confirmed);
  // An earlier approved prefix retained inside a currently approved history.
  [[nodiscard]] static bool verifies_historical_cut(
      const RolloutScopeV1& scope,const RolloutConfirmationCutV1& historical,
      const RolloutConfirmationCutV1& current);
  // Read an exact, currently published approved cut without taking the
  // active writer's lock. A later rollback invalidates the old cut.
  [[nodiscard]] static std::optional<RolloutPolicyV1> approved_policy_for(
      const RolloutScopeV1& scope,const RolloutConfirmationCutV1& confirmed,
      std::uint64_t quote_sequence);
  [[nodiscard]] std::optional<RolloutPolicyV1> policy_for(
      std::uint64_t quote_sequence) const;
};

} // namespace gtrader::strategy_sim

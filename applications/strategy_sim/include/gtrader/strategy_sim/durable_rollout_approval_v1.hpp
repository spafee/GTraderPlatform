#pragma once

#include <gtrader/strategy_sim/durable_rollout_policy_v1.hpp>

#include <filesystem>
#include <optional>

namespace gtrader::strategy_sim {

// An operator-chosen, one-time approval file. Publishing does not attach the
// cut to a ledger or select a rollout stage. A failed publish can leave an
// incomplete path that must be handled explicitly; O_EXCL never overwrites it.
// read() checks the approval bytes and the current ledger bytes, but the
// caller must still pass the cut to ledger recovery for policy validation.
class DurableRolloutApprovalV1 {
public:
  [[nodiscard]] static bool publish(const std::filesystem::path& approval_path,
      const RolloutConfirmationCutV1& cut);
  [[nodiscard]] static std::optional<RolloutConfirmationCutV1> read(
      const std::filesystem::path& approval_path);
  [[nodiscard]] static std::optional<RolloutConfirmationCutV1> read_historical(
      const std::filesystem::path& approval_path,
      const RolloutScopeV1& scope,
      const std::filesystem::path& current_approval_path,
      const RolloutConfirmationCutV1& current);
};

} // namespace gtrader::strategy_sim

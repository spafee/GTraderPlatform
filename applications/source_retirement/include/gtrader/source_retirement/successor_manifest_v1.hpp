#pragma once

#include <gtrader/source_retirement/retirement_history_v1.hpp>

#include <filesystem>
#include <array>
#include <functional>
#include <optional>
#include <vector>

namespace gtrader::source_retirement {

enum class RetirementSourceStateV1 {
  Active,
  RetirementPending,
  RetiredHistory,
  Unavailable,
};

enum class RetirementSourceReasonV1 {
  None,
  HistoricalEvidenceInvalid,
  SourceNotRegistered,
  CurrentInputsInvalid,
  CurrentJournalInvalid,
  RiskCheckpointInvalid,
  PositionCheckpointInvalid,
  SourceJournalInvalid,
  ConsumerBehind,
};

struct RetirementSourceObservationV1 {
  RetirementSourceStateV1 state{};
  execution::IngressStreamV1 source{};
  RetirementSourceReasonV1 reason{};
  std::filesystem::path artifact;
};

// One local read cut, not a durable checkpoint or a cross-host token.
struct RetirementCombinedReadV1 {
  positions::PositionDeltaProjectionV2 position;
  risk::QuantityRiskScopeV1 risk_scope{};
  std::uint64_t risk_reserved_lots{};
  std::array<std::uint64_t,4> successor_cut{};
  std::array<std::uint64_t,3> risk_journal_cut{};
  std::array<std::uint64_t,4> risk_checkpoint_cut{};
  std::array<std::uint64_t,4> position_checkpoint_cut{};
};

// GTM4 describes one retained historical source and all registered sources.
// Its state remains local/offline evidence. Consumers cannot skip the
// retained WAL when rebuilding from origin.
class DurableSuccessorManifestV1 {
  using Cut=std::array<std::uint64_t,4>;
  struct Entry {
    execution::IngressStreamV1 stream;
    std::filesystem::path path;
    std::uint64_t device{},inode{},terminal{},last_sequence{};
    bool retired{};
  };
  std::filesystem::path path_;
  Cut self_{},predecessor_{},transition_{},registry_{},oms_{},risk_{};
  std::filesystem::path predecessor_path_,transition_path_,registry_path_;
  std::filesystem::path oms_path_,risk_path_;
  std::vector<Entry> entries_;
  std::uint64_t generation_{};
  [[nodiscard]] static std::optional<DurableSuccessorManifestV1>
  recover_checked(const std::filesystem::path& path,
                  const DurableRetirementTransitionV1& transition,
                  const RetirementHistoryInputsV1& history,
                  bool historical_prefix);
public:
  [[nodiscard]] static std::optional<DurableSuccessorManifestV1> publish(
      const std::filesystem::path& path,
      const DurableRetirementTransitionV1& transition,
      const RetirementHistoryInputsV1& history,
      const RetirementReadinessInputsV1& current,
      std::function<int(int)> before_sync={});
  [[nodiscard]] static std::optional<DurableSuccessorManifestV1> recover(
      const std::filesystem::path& path,
      const DurableRetirementTransitionV1& transition,
      const RetirementHistoryInputsV1& history);
  [[nodiscard]] static std::optional<DurableSuccessorManifestV1>
  recover_historical_prefix(const std::filesystem::path& path,
      const DurableRetirementTransitionV1& transition,
      const RetirementHistoryInputsV1& history,
      const std::array<std::uint64_t,4>& expected_cut);
  // Later registrations may extend GTS1 while the immutable GTM4 retirement
  // frame and its original source/OMS/Risk prefixes remain valid. This does
  // not certify the current source set or consumer checkpoints.
  [[nodiscard]] bool validates_historical_prefix(
      const DurableRetirementTransitionV1& transition,
      const RetirementHistoryInputsV1& history) const;
  [[nodiscard]] std::array<std::uint64_t,4> bound_cut() const noexcept {
    return self_;
  }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] RetirementSourceStateV1 state(
      const execution::IngressStreamV1& stream,
      const RetirementHistoryInputsV1& history,
      const RetirementReadinessInputsV1& current) const;
  [[nodiscard]] RetirementSourceObservationV1 inspect(
      const execution::IngressStreamV1& stream,
      const RetirementHistoryInputsV1& history,
      const RetirementReadinessInputsV1& current) const;
  // Rebuild from the complete active plus retained-history set only after
  // both durable consumer checkpoints and the historical lineage verify.
  [[nodiscard]] std::optional<positions::PositionDeltaProjectionV2>
  rebuild_position(const RetirementHistoryInputsV1& history,
                   const RetirementReadinessInputsV1& current,
                   const std::vector<positions::OpenedCorrectionSourceV2>&
                       opened_corrections={}) const;
  [[nodiscard]] std::optional<RetirementCombinedReadV1> read_combined(
      const RetirementHistoryInputsV1& history,
      const RetirementReadinessInputsV1& current,
      risk::QuantityRiskScopeV1 scope,
      const std::vector<positions::OpenedCorrectionSourceV2>&
          opened_corrections={}) const;
};

} // namespace gtrader::source_retirement

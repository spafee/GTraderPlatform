#pragma once

#include <gtrader/execution_flow/retired_lineage_proof_v1.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <vector>

namespace gtrader::execution_flow {

using MaterializedCutV1=std::array<std::uint64_t,4>;

struct HistoricalBaselineReferenceV1 {
  std::filesystem::path archive_path;
  MaterializedCutV1 archive_cut{};
  std::filesystem::path baseline_path;
  MaterializedCutV1 baseline_cut{};
  std::uint16_t archive_version{1};
  std::uint16_t baseline_version{1};
};
struct MaterializedBoundFileV1 {
  std::filesystem::path path;
  MaterializedCutV1 cut{};
};
struct MaterializedLotV1 {
  std::uint64_t tenant_id{},account_id{},instrument_id{};
  std::int64_t lots{};
  auto operator<=>(const MaterializedLotV1&) const = default;
};
struct MaterializedFactIdentityV1 {
  std::uint64_t tenant_id{},venue_id{},venue_session_id{},fact_id{};
  auto operator<=>(const MaterializedFactIdentityV1&) const = default;
};
struct MaterializedCorrectionRevisionV1 {
  std::uint64_t tenant_id{},venue_id{},venue_session_id{},execution_id{};
  std::uint64_t correction_id{},predecessor_revision{},revision{};
  auto operator<=>(const MaterializedCorrectionRevisionV1&) const = default;
};
struct MaterializedRiskScopeV1 {
  std::uint64_t tenant_id{},account_id{},instrument_id{};
  std::uint64_t maximum_lots{},reserved_lots{};
  auto operator<=>(const MaterializedRiskScopeV1&) const = default;
};
struct MaterializedRiskTokenV1 {
  std::uint64_t token{},tenant_id{},account_id{},instrument_id{};
  std::uint64_t command_id{},intent_id{},open_lots{},remaining_lots{};
  std::uint64_t cancelled_pending_late_fill{};
  std::uint64_t order_id{},order_revision{},reservation_id{};
  std::uint64_t cancel_event_id{};
  auto operator<=>(const MaterializedRiskTokenV1&) const = default;
};

struct MaterializedBaselinePayloadV1 {
  MaterializedBoundFileV1 risk_checkpoint,position_checkpoint;
  MaterializedBoundFileV1 oms,risk;
  std::vector<MaterializedBoundFileV1> correction_evidence;
  std::vector<MaterializedLotV1> lots;
  std::vector<MaterializedFactIdentityV1> execution_identities;
  std::vector<MaterializedFactIdentityV1> correction_identities;
  std::vector<MaterializedCorrectionRevisionV1> correction_revisions;
  std::vector<MaterializedRiskScopeV1> risk_scopes;
  std::vector<MaterializedRiskTokenV1> risk_tokens;
};

// CRC/seal-checked frame contents only. No source, lineage or business
// evidence has been verified against current files by this inspection.
struct MaterializedBaselineFrameV1 {
  MaterializedCutV1 self_cut{};
  std::array<MaterializedBoundFileV1,4> lineage;
  std::vector<ActiveSourcePrefixCutV1> covered;
  MaterializedBaselinePayloadV1 payload;
};

// GHB1's neutral sealed format. Codec publication alone is not business
// authority: source_retirement checks Risk/OMS/Position before and after it.
class MaterializedBaselineFormatV1 {
  std::filesystem::path path_;
  MaterializedCutV1 self_{};
  HistoricalBaselineReferenceV1 reference_;
  MaterializedCutV1 transition_{},history_{},current_{};
  MaterializedBaselinePayloadV1 payload_;
  std::vector<ActiveSourcePrefixCutV1> covered_;

public:
  [[nodiscard]] static std::optional<MaterializedBaselineFrameV1>
  inspect_frame(const std::filesystem::path& path,
                std::optional<MaterializedCutV1> expected_cut={});
  // Checks the neutral payload's bound file prefixes without consulting an
  // Ingress WAL. This does not validate source membership or retired roles.
  [[nodiscard]] static bool verify_payload_evidence(
      const MaterializedBaselinePayloadV1& payload);
  [[nodiscard]] static std::optional<MaterializedBaselineFormatV1> publish(
      const std::filesystem::path& path,
      const RetiredLineageProofV1& proof,
      const MaterializedBaselinePayloadV1& payload,
      const HistoricalFactArchiveV1& archive,
      const DurableIngressSourceRegistry& registry,
      const DurableSourceManifestV1& current_manifest,
      std::function<int(int)> before_sync={});
  [[nodiscard]] static std::optional<MaterializedBaselineFormatV1> recover(
      const std::filesystem::path& path,
      std::optional<MaterializedCutV1> expected_cut,
      const RetiredLineageProofV1& proof,
      const HistoricalFactArchiveV1& archive,
      const DurableIngressSourceRegistry& registry,
      const DurableSourceManifestV1& current_manifest,
      RetiredWalAccessV1 retired_wal_access=RetiredWalAccessV1::FullPrefix);
  [[nodiscard]] const HistoricalBaselineReferenceV1& reference()
      const noexcept { return reference_; }
  [[nodiscard]] MaterializedCutV1 bound_cut() const noexcept { return self_; }
  [[nodiscard]] const MaterializedBaselinePayloadV1& payload()
      const noexcept { return payload_; }
  [[nodiscard]] const std::vector<ActiveSourcePrefixCutV1>& covered_cuts()
      const noexcept { return covered_; }
};

} // namespace gtrader::execution_flow

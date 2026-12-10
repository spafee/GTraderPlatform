#pragma once
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <gtrader/risk/quantity_risk_ledger_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/execution/fact_ledger.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>
#include <gtrader/execution_flow/materialized_baseline_format_v1.hpp>
#include <gtrader/execution_flow/cumulative_baseline_format_v2.hpp>
#include <gtrader/execution_flow/legacy_pair_quarantine_v1.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <tuple>
#include <vector>

namespace gtrader::risk {

enum class RiskJournalOpenModeV1 : std::uint8_t {
  CreateIfMissing, RecoverExisting
};
enum class RiskJournalStatusV1 : std::uint8_t {
  Ready, WriterBusy, Missing, Corrupt, SourceUnavailable, IoError
};
enum class PendingFillSideV1 : std::uint8_t {
  MissingBoth, RiskOnly, OmsOnly
};
struct PendingExternalFillV1 {
  execution::TradeReportV1 report{};
  std::uint64_t token{},reservation_id{},oms_command_id{};
  std::size_t source_index{};
  PendingFillSideV1 side{PendingFillSideV1::MissingBoth};
};
enum class PendingCancelSideV1 : std::uint8_t {
  MissingBoth, RiskOnly, OmsOnly
};
struct PendingExternalCancelV1 {
  contracts::ExternalCancelConfirmedV1 fact{};
  std::uint64_t token{},oms_command_id{};
  std::size_t source_index{};
  PendingCancelSideV1 side{PendingCancelSideV1::MissingBoth};
};
enum class RiskSourceDiscoveryStatusV1 : std::uint8_t {
  Ready, NeedsReconciliation, EvidenceUnavailable
};
struct LegacyMigrationPublicationCutV1 {
  execution_flow::LegacyPairQuarantineFileCutV1 inventory;
  std::vector<std::uint64_t> pairs,routes,directory;
  bool operator==(const LegacyMigrationPublicationCutV1&) const = default;
};
struct RiskSourceDiscoveryOutcomeV1 {
  RiskSourceDiscoveryStatusV1 status{
      RiskSourceDiscoveryStatusV1::EvidenceUnavailable};
  std::vector<PendingExternalFillV1> pending_fills;
  std::vector<PendingExternalCancelV1> pending_cancels;
  std::vector<execution_flow::LegacyPairQuarantineEntryV1> legacy_blockers;
  std::optional<LegacyMigrationPublicationCutV1> migration_cut;
};
struct RiskCorrectionEvidenceV1 {
  const execution::ExecutionIngressJournal* correction_ingress{};
  const execution::DurableCorrectionJournalV2* corrections{};
  const execution_flow::DurableCorrectionRecoveryV2* recovery{};
  const oms::DurableReservationLedger* oms{};
};
// Optional deterministic injection point between staging-name enumeration
// and the lstat checks performed by the migration inventory scan.
struct RiskMigrationScanHooksV1 {
  std::function<void(const std::filesystem::path&)> after_staging_entry_list;
};
struct CorrectionJournalPrefixV1 {
  std::uint64_t device{},inode{},byte_size{};
  std::uint32_t crc32{};
  bool operator==(const CorrectionJournalPrefixV1&) const = default;
};

// Minted only by the durable Risk ledger after checking all four journals.
class DurableCorrectionPublicationEvidenceV1 {
  friend class DurableQuantityRiskLedgerV1;
  execution::ExecutionCorrectionV2 event_;
  std::uint64_t risk_token_,oms_command_id_;
  execution::IngressFileIdentityV1 source_file_;
  execution::IngressClassifiedPrefixCutV1 source_prefix_;
  CorrectionJournalPrefixV1 correction_,checkpoint_,oms_,risk_;

  DurableCorrectionPublicationEvidenceV1(
      const execution::ExecutionCorrectionV2& event,
      std::uint64_t risk_token,std::uint64_t oms_command_id,
      execution::IngressFileIdentityV1 source_file,
      execution::IngressClassifiedPrefixCutV1 source_prefix,
      CorrectionJournalPrefixV1 correction,CorrectionJournalPrefixV1 checkpoint,
      CorrectionJournalPrefixV1 oms,CorrectionJournalPrefixV1 risk) noexcept
      :event_(event),risk_token_(risk_token),oms_command_id_(oms_command_id),
       source_file_(source_file),source_prefix_(source_prefix),
       correction_(correction),checkpoint_(checkpoint),oms_(oms),risk_(risk) {}
public:
  [[nodiscard]] const auto& event() const noexcept { return event_; }
  [[nodiscard]] auto risk_token() const noexcept { return risk_token_; }
  [[nodiscard]] auto oms_command_id() const noexcept { return oms_command_id_; }
  [[nodiscard]] const auto& source_file() const noexcept { return source_file_; }
  [[nodiscard]] const auto& source_prefix() const noexcept { return source_prefix_; }
  [[nodiscard]] const auto& correction_prefix() const noexcept { return correction_; }
  [[nodiscard]] const auto& checkpoint_prefix() const noexcept { return checkpoint_; }
  [[nodiscard]] const auto& oms_prefix() const noexcept { return oms_; }
  [[nodiscard]] const auto& risk_prefix() const noexcept { return risk_; }
  [[nodiscard]] bool matches(const execution::ExecutionCorrectionV2& event,
      std::uint64_t risk_token,std::uint64_t oms_command_id,
      execution::IngressFileIdentityV1 source_file,
      execution::IngressClassifiedPrefixCutV1 source_prefix) const noexcept;
  bool operator==(const DurableCorrectionPublicationEvidenceV1& other) const noexcept;
};

// Observed durable evidence for one correction. The source prefix is the
// first complete boundary after classification, which can cover later events.
struct VerifiedRiskCorrectionBindingV1 {
  std::uint64_t risk_token{};
  std::uint64_t oms_command_id{};
  execution::IngressFileIdentityV1 source_file{};
  execution::IngressClassifiedPrefixCutV1 source_prefix{};
  std::optional<DurableCorrectionPublicationEvidenceV1> publication{};
};
struct RiskAppliedCorrectionCheckpointV1 {
  execution::ExecutionTargetKeyV2 target{};
  execution::SourceEventKeyV2 original_source{};
  execution::SourceEventKeyV2 correction_source{};
  std::uint64_t correction_id{};
  std::uint64_t predecessor_revision{};
  std::uint64_t applied_revision{};
  std::array<std::uint64_t,3> correction_journal{};
  std::array<std::uint64_t,3> recovery_journal{};
  std::filesystem::path correction_path;
  std::filesystem::path recovery_path;
};

// Local single-writer GRK1 command/result journal. A recovered fill is
// rechecked against the registered Ingress fact before capacity is exposed.
class DurableQuantityRiskLedgerV1 : public RiskAdmissionAuthorityV1,
                                    private runtime::ForkBoundOwnerV1 {
  friend class ExternalCancelReconcilerV1;
  friend class ExternalFillReconcilerV1;
  using Fields=std::array<std::uint64_t,24>;
  using CorrectionFields=std::array<std::uint64_t,52>;
  std::filesystem::path path_;
  const execution_flow::DurableSourceManifestV1& manifest_;
  const execution_flow::DurableIngressSourceRegistry& registry_;
  int descriptor_{-1};
  std::uint64_t journal_size_{};
  std::uint32_t journal_crc_{};
  bool healthy_{};
  RiskJournalStatusV1 status_{RiskJournalStatusV1::IoError};
  QuantityRiskLedgerV1 ledger_;
  std::map<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>,Fields> fill_bindings_;
  std::map<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>,Fields> cancel_bindings_;
  std::map<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>,Fields>
      pending_corrections_;
  std::vector<RiskCorrectionEvidenceV1> correction_evidence_;
  execution::IngressReconciliationVerifierV1 reconciliation_verifier_;
  std::function<bool(const execution::TradeReportV1&)> recovery_admission_;
  std::filesystem::path internal_pair_directory_;
  std::filesystem::path internal_route_directory_;
  std::filesystem::path legacy_quarantine_inventory_path_;
  std::filesystem::path legacy_migration_directory_;
  RiskMigrationScanHooksV1 migration_scan_hooks_;
  std::map<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>,CorrectionFields>
      correction_bindings_;
  // Owned paths are used after constructor/call return; evidence pointers
  // above are only borrowed during recovery and never dereferenced later.
  std::map<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>,
           std::array<std::filesystem::path,4>> correction_paths_;
  struct BaselineState {
    execution_flow::HistoricalBaselineReferenceV1 reference;
    std::optional<execution_flow::RetiredLineageProofV1> proof;
    std::optional<execution_flow::HistoricalBaselineReferenceV2> cumulative;
    std::set<std::size_t> retired_indices;
    execution_flow::HistoricalFactArchiveV1 archive;
    execution_flow::MaterializedBaselinePayloadV1 payload;
    const oms::DurableReservationLedger* oms{};
    std::vector<const execution::ExecutionIngressJournal*> sources;
  };
  std::optional<BaselineState> baseline_;

  void fail(RiskJournalStatusV1 status) noexcept;
  void recover(bool created,
      const std::vector<const execution::ExecutionIngressJournal*>*
          borrowed_sources=nullptr,
      const execution_flow::HistoricalFactArchiveV1* archive=nullptr,
      std::set<std::size_t> retired_indices={});
  DurableQuantityRiskLedgerV1(std::filesystem::path path,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      BaselineState state,
      std::vector<RiskCorrectionEvidenceV1> correction_evidence,
      execution::IngressReconciliationVerifierV1 reconciliation_verifier,
      std::function<bool(const execution::TradeReportV1&)> recovery_admission);
  DurableQuantityRiskLedgerV1(std::filesystem::path path,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      int read_only_descriptor,
      std::vector<RiskCorrectionEvidenceV1> correction_evidence,
      const std::vector<const execution::ExecutionIngressJournal*>& sources,
      execution::IngressReconciliationVerifierV1 reconciliation_verifier,
      std::function<bool(const execution::TradeReportV1&)> recovery_admission);
  [[nodiscard]] bool ready_to_write();
  [[nodiscard]] bool journal_cut_matches() const;
  [[nodiscard]] bool persist(std::uint16_t type,const Fields& fields);
  [[nodiscard]] bool persist_correction(const CorrectionFields& fields);
  [[nodiscard]] bool correction_evidence_matches() const;
  [[nodiscard]] bool baseline_matches() const;
  [[nodiscard]] bool baseline_facts_reconciled() const;
  [[nodiscard]] bool reconciliation_route_matches(
      std::uint64_t token,std::uint64_t order_id,
      std::uint64_t order_revision,std::uint64_t reservation_id) const;
  [[nodiscard]] std::optional<bool> reconciliation_fill_match(
      std::uint64_t token,std::uint64_t tenant,std::uint64_t venue,
      std::uint64_t session,std::uint64_t execution_id,
      std::uint64_t lots) const;
  [[nodiscard]] bool raw_corrections_caught_up() const;
  [[nodiscard]] bool original_fill_source_available(const Fields& fill) const;
  [[nodiscard]] bool source_classified_or_corrected(
      const execution::ExecutionIngressJournal& source) const;

public:
  [[nodiscard]] static std::unique_ptr<DurableQuantityRiskLedgerV1>
  recover_from_baseline(std::filesystem::path path,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const oms::DurableReservationLedger& oms,
      const execution_flow::HistoricalFactArchiveV1& archive,
      const execution_flow::HistoricalBaselineReferenceV1& reference,
      const execution_flow::RetiredLineageProofV1& proof,
      const std::vector<const execution::ExecutionIngressJournal*>&
          active_sources,
      std::vector<RiskCorrectionEvidenceV1> correction_evidence={},
      execution::IngressReconciliationVerifierV1 reconciliation_verifier={},
      std::function<bool(const execution::TradeReportV1&)>
          recovery_admission={});
  [[nodiscard]] static std::unique_ptr<DurableQuantityRiskLedgerV1>
  recover_from_cumulative_baseline(std::filesystem::path path,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      const oms::DurableReservationLedger& oms,
      const execution_flow::HistoricalBaselineReferenceV2& reference,
      const std::vector<const execution::ExecutionIngressJournal*>&
          active_sources,
      std::vector<RiskCorrectionEvidenceV1> correction_evidence={},
      execution::IngressReconciliationVerifierV1 reconciliation_verifier={},
      std::function<bool(const execution::TradeReportV1&)>
          recovery_admission={});
  DurableQuantityRiskLedgerV1(std::filesystem::path path,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      RiskJournalOpenModeV1 mode=RiskJournalOpenModeV1::CreateIfMissing,
      std::vector<RiskCorrectionEvidenceV1> correction_evidence={},
      execution::IngressReconciliationVerifierV1 reconciliation_verifier={},
      std::function<bool(const execution::TradeReportV1&)>
          recovery_admission={},
      // Optional dedicated GTB/GIR1 directories for shared source scans.
      // A legacy V1/V2 pair requires a verified migration disposition.
      std::filesystem::path internal_pair_directory={},
      std::filesystem::path internal_route_directory={},
      std::filesystem::path legacy_quarantine_inventory_path={},
      std::filesystem::path legacy_migration_directory={},
      RiskMigrationScanHooksV1 migration_scan_hooks={});
  [[nodiscard]] bool legacy_migration_enabled() const noexcept {
    return !legacy_migration_directory_.empty();
  }
  [[nodiscard]] const std::filesystem::path& legacy_migration_directory() const noexcept {
    return legacy_migration_directory_;
  }
  [[nodiscard]] const std::filesystem::path& legacy_quarantine_inventory_path() const noexcept {
    return legacy_quarantine_inventory_path_;
  }
  [[nodiscard]] bool legacy_migration_cut_is_current(
      const LegacyMigrationPublicationCutV1& cut) const;
  // Recovery variant for a storage owner that already holds the exact
  // registered Ingress source locks on its worker thread.
  DurableQuantityRiskLedgerV1(std::filesystem::path path,
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry,
      RiskJournalOpenModeV1 mode,
      const std::vector<const execution::ExecutionIngressJournal*>& sources,
      std::vector<RiskCorrectionEvidenceV1> correction_evidence={});
  // The ledger owns an open writer descriptor. Destroy it on the storage
  // worker, outside HotPathIoScopeV1, so closing it cannot release the WAL
  // lease from a business-owner callback.
  ~DurableQuantityRiskLedgerV1();
  DurableQuantityRiskLedgerV1(const DurableQuantityRiskLedgerV1&)=delete;
  DurableQuantityRiskLedgerV1& operator=(
      const DurableQuantityRiskLedgerV1&)=delete;

  [[nodiscard]] bool healthy() const noexcept { return healthy_; }
  [[nodiscard]] std::optional<execution_flow::MaterializedBoundFileV1>
  baseline_prior_checkpoint(
      const execution_flow::HistoricalBaselineReferenceV1& reference) const;
  [[nodiscard]] std::optional<execution_flow::MaterializedBoundFileV1>
  baseline_prior_checkpoint(
      const execution_flow::HistoricalBaselineReferenceV2& reference) const;
  [[nodiscard]] bool baseline_active_sources_match(
      const execution_flow::HistoricalBaselineReferenceV1& reference,
      const std::vector<const execution::ExecutionIngressJournal*>& sources)
      const;
  [[nodiscard]] bool baseline_active_sources_match(
      const execution_flow::HistoricalBaselineReferenceV2& reference,
      const std::vector<const execution::ExecutionIngressJournal*>& sources)
      const;
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] RiskJournalStatusV1 status() const noexcept { return status_; }
  [[nodiscard]] bool path_identity_matches() const noexcept;
  [[nodiscard]] bool matches_source_generation(
      const execution_flow::DurableSourceManifestV1& manifest,
      const execution_flow::DurableIngressSourceRegistry& registry) const;
  // Observed file cut only; it does not prove consumer reconciliation.
  [[nodiscard]] std::optional<std::array<std::uint64_t,3>> journal_position()
      const noexcept;
  // Check that a published GRK prefix survived an authorized append.
  [[nodiscard]] bool validates_journal_prefix(
      const CorrectionJournalPrefixV1& prefix) const;
  [[nodiscard]] bool verified_fill_binding(
      std::uint64_t token,std::uint64_t oms_command_id,
      const execution::TradeReportV1& report,
      const execution::ExecutionIngressJournal& source) const;
  // Read-only proof for a fill inside a complete historical source boundary.
  // It can verify an earlier fill while a later correction is still pending.
  [[nodiscard]] bool verified_fill_at_classified_cut(
      std::uint64_t token,std::uint64_t reservation_id,std::uint64_t oms_command_id,
      const execution::TradeReportV1& report,
      const execution::ExecutionIngressJournal& source) const;
  [[nodiscard]] bool set_limit(QuantityRiskScopeV1 scope,
                               std::uint64_t maximum);
  [[nodiscard]] bool correction_eligible(
      std::uint64_t token,const execution::TradeReportV1& original,
      const execution::ExecutionCorrectionV2& correction,
      std::uint64_t oms_command_id) const;
  // Worker preflight for a correction whose original fill must already have
  // converged to the exact successful OMS command recorded by Risk.
  [[nodiscard]] bool correction_eligible(
      std::uint64_t token,const execution::TradeReportV1& original,
      const execution::ExecutionCorrectionV2& correction,
      std::uint64_t oms_command_id,
      const oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& original_ingress,
      std::optional<std::uint64_t> expected_reservation=std::nullopt) const;
  // Fsync a conservative admission barrier before OMS/GTR2 may advance.
  [[nodiscard]] bool register_pending_correction(
      std::uint64_t token,const execution::TradeReportV1& original,
      const execution::ExecutionIngressJournal& correction_ingress,
      const execution::ExecutionCorrectionV2& correction,
      const execution::DurableCorrectionJournalV2& corrections,
      const execution_flow::DurableCorrectionRecoveryV2& recovery);
  [[nodiscard]] AdmissionResultV1 admit(
      std::uint64_t command_id,
      const contracts::ExecutionIntentV1& intent);
  [[nodiscard]] bool verifies(const AdmissionV1& admission,
      const contracts::ExecutionIntentV1& intent) const override;
  [[nodiscard]] bool bind_route(std::uint64_t token,
      std::uint64_t order_id,std::uint64_t order_revision,
      std::uint64_t reservation_id) override;
  [[nodiscard]] bool route_matches(std::uint64_t token,
      std::uint64_t order_id,std::uint64_t order_revision,
      std::uint64_t reservation_id) const;
  [[nodiscard]] std::optional<bool> fill_match(
      std::uint64_t token,std::uint64_t tenant,std::uint64_t venue,
      std::uint64_t session,std::uint64_t execution_id,
      std::uint64_t lots) const;
  // Persist the OMS command binding before either economic journal update.
  [[nodiscard]] bool register_fill(std::uint64_t token,
      std::uint64_t oms_command_id,
      const execution::TradeReportV1& report,
      const oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& ingress);
  // Fsync an exact confirmed-fact binding before changing OMS or Risk.
  [[nodiscard]] bool register_cancel(std::uint64_t token,
      std::uint64_t oms_command_id,
      const contracts::ExternalCancelConfirmedV1& fact,
      const oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& ingress);
  // Check the exact registration without appending. False means absent and
  // nullopt means conflicting or unverifiable authority.
  [[nodiscard]] std::optional<bool> cancel_registration_matches(
      std::uint64_t token,std::uint64_t oms_command_id,
      const contracts::ExternalCancelConfirmedV1& fact,
      const execution::ExecutionIngressJournal& source) const;
  [[nodiscard]] CancelStatusV1 transfer_cancel(std::uint64_t token,
      const contracts::ExternalCancelConfirmedV1& fact,
      const execution::ExecutionIngressJournal& ingress);
  // Read-only observed cut of all opened, registered Ingress sources.
  [[nodiscard]] std::optional<std::vector<PendingExternalFillV1>>
  discover_unreconciled(
      const oms::DurableReservationLedger& oms,
      const execution_flow::OpenedIngressSourcesV1& sources) const;
  [[nodiscard]] std::optional<std::vector<PendingExternalFillV1>>
  discover_unreconciled(
      const oms::DurableReservationLedger& oms,
      const std::vector<const execution::ExecutionIngressJournal*>& sources)
      const;
  [[nodiscard]] std::optional<std::vector<PendingExternalCancelV1>>
  discover_unreconciled_cancels(
      const oms::DurableReservationLedger& oms,
      const execution_flow::OpenedIngressSourcesV1& sources) const;
  [[nodiscard]] std::optional<std::vector<PendingExternalCancelV1>>
  discover_unreconciled_cancels(
      const oms::DurableReservationLedger& oms,
      const std::vector<const execution::ExecutionIngressJournal*>& sources)
      const;
  // Exact durable binding lookup for an already converged cancel. All source,
  // Risk and OMS records are rechecked at the observed cuts before returning.
  [[nodiscard]] std::optional<PendingExternalCancelV1>
  verified_cancel_binding(
      const contracts::ExternalCancelConfirmedV1& fact,
      const oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& source,
      const execution::IngressStreamV1& stream,
      const execution::IngressFileIdentityV1& file,
      const execution::IngressClassifiedPrefixCutV1& prefix) const;
  // Verify only this historical effect at its first complete source boundary.
  // Recovery may use this before a later correction converges. It does not
  // establish readiness of the current Position or of the full source.
  [[nodiscard]] std::optional<PendingExternalCancelV1>
  verified_cancel_at_classified_cut(
      const contracts::ExternalCancelConfirmedV1& fact,
      const oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& source,
      const execution::IngressStreamV1& stream,
      const execution::IngressFileIdentityV1& file,
      const execution::IngressClassifiedPrefixCutV1& prefix) const;
  // Check whether both ledgers already recorded this exact durable fact.
  // This check cannot certify an Ingress classification boundary.
  [[nodiscard]] bool durable_cancel_effect_matches(
      const contracts::ExternalCancelConfirmedV1& fact,
      const oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& source) const;
  [[nodiscard]] RiskSourceDiscoveryOutcomeV1 discover_unreconciled_sources(
      const oms::DurableReservationLedger& oms,
      const std::vector<const execution::ExecutionIngressJournal*>& sources)
      const;
  [[nodiscard]] bool oms_consistent(
      const oms::DurableReservationLedger& oms) const override;
  // Worker-side lookup only. Validates the exact classified event and its
  // committed Risk/OMS binding without applying or appending any event.
  [[nodiscard]] std::optional<VerifiedRiskCorrectionBindingV1>
  verified_correction_binding(
      const execution::ExecutionCorrectionV2& event,
      const RiskCorrectionEvidenceV1& evidence) const;
  // The complete durable GRK2 correction set at this local Risk cut.
  [[nodiscard]] std::optional<std::vector<RiskAppliedCorrectionCheckpointV1>>
  applied_corrections_snapshot() const;
  [[nodiscard]] ConsumeStatusV1 consume_fill(
      std::uint64_t token,const execution::TradeReportV1& report,
      const execution::ExecutionIngressJournal& ingress);
  [[nodiscard]] RiskCorrectionStatusV1 apply_correction(
      std::uint64_t token,const execution::TradeReportV1& original,
      const execution::ExecutionIngressJournal& correction_ingress,
      const execution::ExecutionCorrectionV2& correction,
      const execution::DurableCorrectionJournalV2& corrections,
      const execution_flow::DurableCorrectionRecoveryV2& recovery,
      const oms::DurableReservationLedger& oms);
  [[nodiscard]] std::optional<std::uint64_t> reserved_lots(
      QuantityRiskScopeV1 scope) const;
  // Read-only replayed GRK liabilities at one validated local evidence cut.
  [[nodiscard]] std::optional<RiskLiabilitySnapshotV1>
  liabilities_snapshot() const;
  // Reparse GRK into a separate ledger against caller-held source locks.
  // Used only to audit a sealed offline baseline; does not expose a writer.
  [[nodiscard]] std::optional<RiskLiabilitySnapshotV1>
  replay_liabilities_snapshot(const oms::DurableReservationLedger& oms,
      const std::vector<const execution::ExecutionIngressJournal*>& sources,
      const std::vector<RiskCorrectionEvidenceV1>& corrections) const;
};

} // namespace gtrader::risk

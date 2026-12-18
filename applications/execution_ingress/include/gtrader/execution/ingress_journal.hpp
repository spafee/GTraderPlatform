#pragma once
#include <gtrader/execution/ingress_stream_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <gtrader/execution/fact_ledger.hpp>
#include <gtrader/execution/correction_v2.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <array>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace gtrader::execution {

class DurableCorrectionJournalV2;

enum class AckLevel : std::uint8_t {
  TransportAccepted,
  DurableCommitted,
  BusinessApplied
};

enum class IngressAppendStatus : std::uint8_t {
  DurableCommitted,
  Replay,
  Invalid,
  OutOfOrder,
  SequenceGap,
  BusinessPending,
  BusinessApplied,
  ClassifiedNonEconomic,
  IdentityConflict,
  ExecutionConflict,
  IoError,
  CorruptJournal,
  UnsupportedVersion,
  NotHealthy,
  RawDurable,
  AdmissionUnavailable,
  ReconciliationCommitted
};

enum class JournalRecoveryStatus : std::uint8_t {
  Ready,
  RecoveredTornTail,
  WriterBusy,
  IoError,
  CorruptJournal,
  UnsupportedVersion,
  BusinessConflict,
  SourceMismatch,
  UnclassifiedRaw
};

struct IngressFileIdentityV1 {
  std::uint64_t device{};
  std::uint64_t inode{};
};

// Exact on-disk evidence for a trailing V7 report. This is not an
// authorization or a classified source cut.
struct IngressUnclassifiedRawCutV1 {
  IngressStreamV1 stream{};
  IngressFileIdentityV1 file{};
  std::uint64_t event_id{},sequence{},byte_size{};
  std::uint32_t prefix_crc32{},frame_crc32{};
};

// The Journal persists this value but does not interpret authority_bytes.
// A versioned external verifier must bind them to durable route authority.
struct IngressReconciliationWitnessV1 {
  std::uint16_t version{1};
  IngressUnclassifiedRawCutV1 raw{};
  std::vector<std::uint8_t> authority_bytes;
};
class IngressReconciliationVerificationV1 {
  bool verified_{};
  std::uint64_t external_reservation_id_{};

public:
  // Existing report verifiers can establish authority without a route binding.
  constexpr IngressReconciliationVerificationV1(bool verified) noexcept
      :verified_(verified) {}
  [[nodiscard]] static constexpr IngressReconciliationVerificationV1
  for_external_reservation(std::uint64_t reservation_id) noexcept {
    IngressReconciliationVerificationV1 result(reservation_id!=0);
    result.external_reservation_id_=reservation_id;
    return result;
  }
  [[nodiscard]] constexpr explicit operator bool() const noexcept {
    return verified_;
  }
  [[nodiscard]] constexpr std::uint64_t external_reservation_id() const noexcept {
    return external_reservation_id_;
  }
};
using IngressReconciliationVerifierV1=
    std::function<IngressReconciliationVerificationV1(
        const TradeReportV1&,const IngressReconciliationWitnessV1&)>;

// A fully classified raw-sequence boundary at a committed GTW6 frame end.
// It is a WAL byte prefix, not a consumer checkpoint or a correction proof.
struct IngressClassifiedPrefixCutV1 {
  bool operator==(const IngressClassifiedPrefixCutV1&) const = default;
  std::uint64_t sequence{};
  std::uint64_t byte_size{};
  std::uint32_t crc32{};
};

enum class IngressOpenMode : std::uint8_t {
  CreateIfMissing, RecoverExisting
};

struct IngressAppendResult {
  IngressAppendStatus status{IngressAppendStatus::NotHealthy};
  AckLevel ack{AckLevel::TransportAccepted};
  AppendStatus business_status{AppendStatus::Invalid};
};

enum class RawCorrectionClassificationStatusV1 : std::uint8_t {
  Classified, Replay, MissingRaw, EvidenceUnavailable,
  IdentityConflict, IoError, NotHealthy
};

struct GapBackfillState {
  std::uint64_t expected_sequence{};
  std::uint64_t observed_sequence{};
  std::uint64_t first_attempt_at{};
  std::uint64_t last_attempt_at{};
  std::uint32_t attempts{};
};

enum class BackfillStatus : std::uint8_t {
  NoGap, Request, Wait, Exhausted, TimedOut, TransportFailed, IoError
};

class BackfillTransport {
public:
  virtual ~BackfillTransport() = default;
  virtual bool request_range(const IngressStreamV1& stream,
                             std::uint64_t from,
                             std::uint64_t through) = 0;
  virtual void alert(const IngressStreamV1& stream,
                     BackfillStatus status) = 0;
};

enum class RepairStatus : std::uint8_t {
  Prepared, NotQuarantined, InvalidCorrection, IoError
};

// Single-writer durable ingress prototype. Calls must be externally serialized.
// The versioned WAL format is explicit and independent of the C++ object layout.
// Own and destroy the writer outside protected owner callbacks. In a marked
// hot scope storage queries refuse evidence and writes deny admission before
// taking the publication fence. Pure in-memory accessors remain available.
class ExecutionIngressJournal : private runtime::ForkBoundOwnerV1 {
  struct Record {
    TradeReportV1 report{};
    bool economic{true};
    bool raw_unclassified{};
  };

  std::filesystem::path path_;
  std::function<int(int)> before_sync_;
  std::function<bool(const TradeReportV1&)> recovery_admission_;
  IngressReconciliationVerifierV1 reconciliation_verifier_;
  IngressStreamV1 stream_;
  int descriptor_{-1};
  bool healthy_{};
  bool strict_trade_history_{};
  std::optional<std::uint64_t> strict_policy_offset_;
  std::uint64_t last_durable_sequence_{};
  std::uint64_t last_classified_sequence_{};
  JournalRecoveryStatus recovery_status_{JournalRecoveryStatus::IoError};
  ExecutionFactLedger ledger_;
  std::optional<Record> pending_;
  std::uint64_t pending_raw_end_{};
  std::uint32_t pending_raw_crc_{};
  std::optional<IngressFileIdentityV1> pending_raw_file_;
  std::optional<TradeReportV1> quarantined_report_;
  std::optional<AppendStatus> quarantine_reason_;
  std::uint64_t quarantined_offset_{};
  bool quarantine_offset_known_{};
  std::optional<GapBackfillState> gap_state_;
  std::map<std::uint64_t, runtime::EventEnvelopeV1> non_economic_;
  std::map<std::uint64_t, std::uint64_t> event_sequences_;
  std::vector<ExecutionCorrectionV2> raw_corrections_;
  struct WalBoundary {
    std::uint64_t size{};
    std::uint32_t checksum{};
  };
  std::map<SourceEventKeyV2,WalBoundary> raw_correction_cuts_;
  std::optional<WalBoundary> observed_wal_cut_;
  std::uint64_t observed_wal_fingerprint_{};
  // A bounded reference for fresh byte comparisons. Disengaged journals
  // continue verifying the entire file with the CRC and fingerprint.
  std::optional<std::vector<std::uint8_t>> observed_wal_image_;
  // Stream state for exactly the retained image. Never used without it.
  runtime::JournalCrc32V1 image_crc_;
  std::map<std::uint64_t,std::array<std::uint64_t,3>>
      classified_correction_cuts_;
  // Built from replayed bytes or the successfully advanced WAL cut. This
  // describes expected content only. A query still verifies the named WAL.
  std::map<std::uint64_t,WalBoundary> complete_prefixes_;
  std::vector<std::pair<TradeReportV1,IngressReconciliationWitnessV1>>
      recovered_reconciliations_;

  void recover();
  void fail(JournalRecoveryStatus status) noexcept;
  [[nodiscard]] bool persist_quarantine(const TradeReportV1& report,
                                        AppendStatus reason);
  [[nodiscard]] bool persist_gap();
  [[nodiscard]] bool recover_gap();
  [[nodiscard]] bool clear_gap() noexcept;
  [[nodiscard]] IngressAppendResult commit_record(const Record& record);
  [[nodiscard]] bool wal_cut_matches() const;
  [[nodiscard]] bool has_recovered_reconciliation(
      std::uint64_t sequence) const noexcept;
  [[nodiscard]] bool reconciliation_authority_matches() const;
  [[nodiscard]] bool recovery_admission_matches() const;
  [[nodiscard]] bool advance_wal_cut(
      const std::vector<std::uint8_t>& expected_frame);
  void recompute_classified_sequence();
  [[nodiscard]] std::optional<std::uint64_t> reconciled_external_reservation(
      const TradeReportV1& report,
      const IngressReconciliationVerifierV1* additional_verifier) const;

public:
  ExecutionIngressJournal(std::filesystem::path path, IngressStreamV1 stream,
                          std::function<int(int)> before_sync = {},
                          IngressOpenMode mode=IngressOpenMode::CreateIfMissing,
                          std::optional<IngressFileIdentityV1> expected_file={},
                          std::function<bool(const TradeReportV1&)>
                              recovery_admission={},
                          IngressReconciliationVerifierV1
                              reconciliation_verifier={});
  ~ExecutionIngressJournal();

  ExecutionIngressJournal(const ExecutionIngressJournal&) = delete;
  ExecutionIngressJournal& operator=(const ExecutionIngressJournal&) = delete;
  ExecutionIngressJournal(ExecutionIngressJournal&&) = delete;
  ExecutionIngressJournal& operator=(ExecutionIngressJournal&&) = delete;

  [[nodiscard]] IngressAppendResult append(const TradeReportV1& report);
  // Persist the source's strict trade policy before accepting any requests.
  [[nodiscard]] bool enable_strict_trade_admission();
  [[nodiscard]] bool strict_trade_admission_enabled() const noexcept {
    return healthy() && strict_trade_history_ && strict_policy_offset_ &&
        static_cast<bool>(recovery_admission_);
  }
  // The source may have a durable policy frame without any sequenced records.
  [[nodiscard]] std::optional<IngressClassifiedPrefixCutV1>
  validated_empty_source_cut() const;
  // Check the canonical zero-sequence cut encoding without opening the WAL.
  [[nodiscard]] static bool valid_source_genesis_cut(
      IngressStreamV1 stream,const IngressClassifiedPrefixCutV1& cut);
  [[nodiscard]] bool validates_source_genesis_cut(
      const IngressClassifiedPrefixCutV1& cut) const;
  // Read-only check before an external durable fill intent can be published.
  [[nodiscard]] bool can_append_fresh_trade(const TradeReportV1& report) const;
  // Strict raw-first path. A durable raw report alone is never a fact or cut.
  [[nodiscard]] IngressAppendResult commit_raw_trade(
      const TradeReportV1& report);
  // Retain a fresh trade whose caller could not establish economic authority.
  // A successful raw write closes this writer for explicit reconciliation.
  [[nodiscard]] IngressAppendResult quarantine_trade(
      const TradeReportV1& report);
  [[nodiscard]] IngressAppendResult classify_raw_trade();
  [[nodiscard]] IngressAppendResult reconcile_unclassified_raw(
      const IngressReconciliationWitnessV1& witness);
  [[nodiscard]] std::optional<TradeReportV1> unclassified_raw_report()
      const noexcept {
    return pending_ && pending_->raw_unclassified ?
        std::optional{pending_->report} : std::nullopt;
  }
  [[nodiscard]] std::optional<IngressUnclassifiedRawCutV1>
  validated_unclassified_raw_cut() const;
  [[nodiscard]] IngressAppendResult append_cancel_confirmed(
      const contracts::ExternalCancelConfirmedV1& fact);
  [[nodiscard]] std::vector<contracts::ExternalCancelConfirmedV1>
  cancel_facts_snapshot() const { return ledger_.cancel_snapshot(); }
  [[nodiscard]] std::vector<runtime::EventEnvelopeV1>
  non_economic_snapshot() const {
    std::vector<runtime::EventEnvelopeV1> result;
    result.reserve(non_economic_.size());
    for (const auto& [sequence,envelope]:non_economic_) {
      (void)sequence;
      result.push_back(envelope);
    }
    return result;
  }
  [[nodiscard]] std::vector<std::pair<std::uint64_t,
      contracts::ExternalCancelConfirmedV1>> cancel_events_snapshot() const {
    std::vector<std::pair<std::uint64_t,
        contracts::ExternalCancelConfirmedV1>> result;
    const auto facts=ledger_.cancel_snapshot();
    result.reserve(facts.size());
    for (const auto& fact:facts)
      result.emplace_back(fact.envelope.producer_sequence,fact);
    return result;
  }
  [[nodiscard]] IngressAppendResult append_non_economic(
      const runtime::EventEnvelopeV1& envelope);
  [[nodiscard]] IngressAppendResult commit_raw_correction(
      const ExecutionCorrectionV2& correction);
  [[nodiscard]] RawCorrectionClassificationStatusV1 classify_raw_correction(
      const ExecutionCorrectionV2& correction,
      const DurableCorrectionJournalV2& logical);
  [[nodiscard]] const std::vector<ExecutionCorrectionV2>& raw_corrections()
      const noexcept { return raw_corrections_; }
  // Read a registered WAL without acquiring its writer lock. A torn or
  // concurrently changing snapshot is unavailable to admission callers.
  // A required trade must be an exact classified fact in the observed WAL.
  [[nodiscard]] static std::optional<std::vector<ExecutionCorrectionV2>>
  observed_raw_corrections(const std::filesystem::path& path,
      IngressStreamV1 stream,IngressFileIdentityV1 identity,
      IngressReconciliationVerifierV1 reconciliation_verifier={},
      std::function<bool(const TradeReportV1&)> recovery_admission={},
      const TradeReportV1* required_trade=nullptr);
  // True for a report sequence replayed through a verified V9 marker.
  [[nodiscard]] bool recovered_via_reconciliation(
      std::uint64_t sequence) const noexcept;
  // The exact WAL prefix observed immediately after a raw correction commit
  // or after recovery. Returns unavailable if that prefix changed in place.
  [[nodiscard]] std::optional<std::pair<std::uint64_t,std::uint32_t>>
  validated_raw_correction_cut(const ExecutionCorrectionV2& event) const;
  // Confirm the observed GTW6 marker and return its bound GTC2 cut.
  [[nodiscard]] std::optional<std::array<std::uint64_t,3>>
  validated_classification_cut(const ExecutionCorrectionV2& event) const;
  // Earliest complete WAL prefix containing the exact classified correction.
  // A late classification can close a gap spanning several raw events.
  [[nodiscard]] std::optional<IngressClassifiedPrefixCutV1>
  validated_correction_visibility_cut(const ExecutionCorrectionV2& event) const;
  // Decoded GTW classification evidence. Pair this callback-free lookup
  // with a held-WAL check before publishing the evidence.
  [[nodiscard]] std::optional<std::array<std::uint64_t,3>>
  observed_classification_cut(std::uint64_t sequence) const noexcept;
  // Confirm that the complete recovered or appended WAL still matches its
  // observed byte cut, including ordinary facts before a correction.
  [[nodiscard]] std::optional<std::pair<std::uint64_t,std::uint32_t>>
  validated_wal_cut() const;
  // Recheck the admission policy for recovered ordinary and V8 reports.
  // The V9 witness policy is checked by validated_wal_cut().
  [[nodiscard]] bool validates_recovery_admission() const;
  // Check the observed WAL bytes and identity without invoking policy callbacks.
  [[nodiscard]] bool observed_wal_matches_disk() const;
  [[nodiscard]] bool observed_wal_matches_disk(
      const std::pair<std::uint64_t,std::uint32_t>& expected_cut) const;
  // Read-only exact economic report proof against the currently named WAL.
  // A matching sequence or file identity alone is insufficient.
  [[nodiscard]] bool durable_report_matches(
      const TradeReportV1& report) const;
  // Query the reservation certified by this journal's V9 verifier for the
  // exact recovered report. Report-only verification yields no reservation.
  [[nodiscard]] std::optional<std::uint64_t> reconciled_external_reservation(
      const TradeReportV1& report) const;
  // Require the caller's authority to certify the same exact reservation.
  [[nodiscard]] std::optional<std::uint64_t> reconciled_external_reservation(
      const TradeReportV1& report,
      const IngressReconciliationVerifierV1& additional_verifier) const;
  // Capture the current complete boundary, or verify a prior boundary
  // through later appends. A numeric sequence cannot be paired with an
  // unrelated byte prefix.
  [[nodiscard]] std::optional<IngressClassifiedPrefixCutV1>
  validated_complete_prefix_cut() const;
  // Return the current complete cut only if the supplied nonempty prefix
  // is valid. A higher returned sequence identifies a stale request.
  [[nodiscard]] std::optional<IngressClassifiedPrefixCutV1>
  validated_head_for_prefix(const IngressClassifiedPrefixCutV1& requested) const;
  // First complete classified boundary covering the given producer sequence.
  // Recovery uses this when a late correction marker closes a group.
  [[nodiscard]] std::optional<IngressClassifiedPrefixCutV1>
  validated_first_complete_prefix_covering(std::uint64_t sequence) const;
  // Recovery only: reconstruct an exact historical classified boundary.
  // A raw durable report without its classification has no such cut.
  [[nodiscard]] std::optional<IngressClassifiedPrefixCutV1>
  validated_classified_prefix_cut(std::uint64_t sequence) const;
  // One WAL scan for all boundaries, repeated after external verifiers.
  // bytes_scanned counts bytes read by these scans, including partial reads.
  [[nodiscard]] std::optional<std::vector<IngressClassifiedPrefixCutV1>>
  validated_classified_prefix_cuts(
      std::uint64_t* bytes_scanned=nullptr) const;
  [[nodiscard]] bool validates_complete_prefix_cut(
      const IngressClassifiedPrefixCutV1& cut) const;
  [[nodiscard]] IngressAppendResult commit_durable(const TradeReportV1& report);
  [[nodiscard]] IngressAppendResult apply_committed();
  [[nodiscard]] std::uint64_t last_durable_sequence() const noexcept;
  [[nodiscard]] std::uint64_t last_classified_sequence() const noexcept;
  // Ordered suffix after the physical classified watermark. true means a
  // raw correction; false means an Ingress business-applied event.
  [[nodiscard]] std::optional<std::vector<std::pair<std::uint64_t,bool>>>
  observed_classification_tail() const;
  [[nodiscard]] IngressStreamV1 stream() const noexcept { return stream_; }
  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }
  [[nodiscard]] bool path_identity_matches() const noexcept;
  [[nodiscard]] std::optional<IngressFileIdentityV1> file_identity()
      const noexcept;
  [[nodiscard]] const ExecutionFactLedger& ledger() const noexcept;
  [[nodiscard]] bool healthy() const noexcept;
  [[nodiscard]] JournalRecoveryStatus recovery_status() const noexcept;
  [[nodiscard]] const std::optional<TradeReportV1>& quarantined_report() const noexcept;
  [[nodiscard]] std::optional<AppendStatus> quarantine_reason() const noexcept;
  [[nodiscard]] const std::optional<GapBackfillState>& gap_state() const noexcept;
  [[nodiscard]] BackfillStatus next_backfill_request(std::uint64_t now_seconds);
  [[nodiscard]] BackfillStatus service_gap(BackfillTransport& transport,
                                           std::uint64_t now_seconds);
  [[nodiscard]] RepairStatus prepare_repair_candidate(
      const TradeReportV1& correction,
      const std::filesystem::path& candidate_path) const;
};

} // namespace gtrader::execution

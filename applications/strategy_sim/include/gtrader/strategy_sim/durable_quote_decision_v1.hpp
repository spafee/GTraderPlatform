#pragma once

#include <gtrader/strategy_sim/quote_intent_v1.hpp>
#include <gtrader/strategy_sim/durable_rollout_policy_v1.hpp>

#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace gtrader::strategy_sim {

class RecoveredQuoteHistoryProofV1;
struct RecoveredQuoteWriterIdentityV1;

enum class DecisionJournalOpenModeV1 : std::uint8_t {
  CreateNew,RecoverExisting
};
enum class DecisionJournalStatusV1 : std::uint8_t {
  Ready,WriterBusy,Missing,Corrupt,IoError,Capacity
};
struct DurableQuoteDecisionRecordV1 {
  NormalizedTopOfBookV1 quote;
  std::uint64_t evaluation_time_ns{};
  QuoteDecisionV1 decision;
};
struct DurableCandidateReceiptV1 {
  std::filesystem::path path;
  std::uint64_t device{},inode{},record_index{};
  std::uint32_t frame_crc{};
  market_reference::MarketReferenceCutV1 reference_cut;
  contracts::ExecutionIntentV1 intent;
};

[[nodiscard]] std::uint64_t candidate_receipt_fingerprint(
    const DurableCandidateReceiptV1& receipt);

// Process-local observation of a successful writer append. Copies share the
// immutable bytes of the acknowledged prefix through the candidate.
class TrustedDurableCandidateReceiptV1 {
  struct Proof {
    DurableCandidateReceiptV1 receipt;
    StrategyIntentConfigV1 config;
    std::vector<std::uint8_t> prefix;
    pid_t writer_pid;
    std::shared_ptr<const RolloutConfirmationCutV1> approved_rollout;
    std::shared_ptr<const RecoveredQuoteWriterIdentityV1> recovery_writer;
  };
  std::shared_ptr<const Proof> proof_;
  explicit TrustedDurableCandidateReceiptV1(std::shared_ptr<const Proof> proof)
      :proof_(std::move(proof)) {}
  friend class DurableQuoteDecisionV1;
public:
  [[nodiscard]] std::size_t prefix_size() const noexcept {
    return proof_ ? proof_->prefix.size() : 0;
  }
  // In-memory command binding. Storage also verifies the durable prefix.
  [[nodiscard]] bool matches_candidate(std::size_t index,
      const contracts::ExecutionIntentV1& intent) const noexcept;
  [[nodiscard]] bool matches_source(const std::filesystem::path& path,
      const StrategyIntentConfigV1& config,
      const market_reference::MarketReferenceCutV1& reference) const noexcept;
  [[nodiscard]] bool matches_rollout(
      const RolloutConfirmationCutV1* approved) const noexcept;
  [[nodiscard]] bool matches_recovered_writer(
      const RecoveredQuoteHistoryProofV1& history) const noexcept;
};

// Fresh QD1 record proof for a plugin overlay. A built-in NoSignal remains
// NoSignal in QD1; this proof never turns it into a route candidate by itself.
class TrustedDurableQuoteRecordReceiptV1 {
  struct Proof {
    std::filesystem::path path;
    StrategyIntentConfigV1 config;
    market_reference::MarketReferenceCutV1 reference;
    std::uint64_t device{},inode{},record_index{};
    std::uint32_t frame_crc{};
    std::vector<std::uint8_t> prefix;
    pid_t writer_pid{};
    std::shared_ptr<const RecoveredQuoteWriterIdentityV1> writer;
  };
  std::shared_ptr<const Proof> proof_;
  explicit TrustedDurableQuoteRecordReceiptV1(std::shared_ptr<const Proof> proof)
      :proof_(std::move(proof)) {}
  friend class DurableQuoteDecisionV1;
public:
  [[nodiscard]] std::size_t prefix_size() const noexcept {
    return proof_ ? proof_->prefix.size() : 0;
  }
};

struct VerifiedDurableQuoteRecordV1 {
  std::uint64_t device{},inode{};
  std::uint64_t record_index{};
  std::uint32_t frame_crc{};
  DurableQuoteDecisionRecordV1 record;
  market_reference::MarketReferenceCutV1 reference_cut;
};

struct RecoveredQuoteCandidateV1 {
  std::uint64_t record_index{};
  std::uint32_t frame_crc{};
  std::uint64_t receipt_fingerprint{};
  contracts::ExecutionIntentV1 intent;
};

struct RecoveredQuoteDecisionV1 {
  std::uint64_t record_index{};
  std::uint32_t frame_crc{};
  DurableQuoteDecisionRecordV1 record;
};

// Independently verified historical candidates for reconciling persisted facts.
class RecoveredQuoteHistoryViewV1 {
public:
  struct Source {
    std::filesystem::path path;
    std::uint64_t device{},inode{};
    market_reference::MarketReferenceCutV1 reference_cut;
  };
private:
  Source source_;
  std::size_t record_count_;
  std::vector<RecoveredQuoteCandidateV1> candidates_;
  std::vector<RecoveredQuoteDecisionV1> decisions_;
  RecoveredQuoteHistoryViewV1(Source source,std::size_t record_count,
      std::vector<RecoveredQuoteCandidateV1> candidates,
      std::vector<RecoveredQuoteDecisionV1> decisions)
      :source_(std::move(source)),record_count_(record_count),
       candidates_(std::move(candidates)),decisions_(std::move(decisions)) {}
  friend class DurableQuoteDecisionV1;
public:
  [[nodiscard]] const Source& source() const noexcept { return source_; }
  [[nodiscard]] std::size_t record_count() const noexcept { return record_count_; }
  // The lookup index is zero-based. The result preserves QD1's one-based index.
  [[nodiscard]] std::optional<RecoveredQuoteCandidateV1> candidate(
      std::size_t index) const;
  // Zero-based lookup of the immutable, semantically replayed QD1 record.
  [[nodiscard]] std::optional<RecoveredQuoteDecisionV1> decision(
      std::size_t index) const;
};

// Process-local proof of the exact prefix accepted by native recovery.
class RecoveredQuoteHistoryProofV1 {
  struct Proof {
    RecoveredQuoteHistoryViewV1::Source source;
    StrategyIntentConfigV1 config;
    std::vector<std::uint8_t> prefix;
    pid_t writer_pid;
    std::shared_ptr<const RecoveredQuoteWriterIdentityV1> writer;
    bool rollout_required;
    std::shared_ptr<const RolloutConfirmationCutV1> active_rollout;
  };
  std::shared_ptr<const Proof> proof_;
  explicit RecoveredQuoteHistoryProofV1(std::shared_ptr<const Proof> proof)
      :proof_(std::move(proof)) {}
  friend class DurableQuoteDecisionV1;
  friend class TrustedDurableCandidateReceiptV1;
public:
  [[nodiscard]] std::size_t prefix_size() const noexcept {
    return proof_ ? proof_->prefix.size() : 0;
  }
  [[nodiscard]] bool writer_active() const noexcept;
  // Startup binds the active writer's approval separately from audited history.
  [[nodiscard]] bool matches_active_rollout(
      const RolloutConfirmationCutV1* approved) const noexcept;
};

// One local, single-writer strategy history for one config and GRF1 cut.
// Recovery permits historical inspection; append needs a matching current
// trusted cut. No feed, route, or venue authority is inferred.
class DurableQuoteDecisionV1 {
  friend class StrategyQuoteEventLoopV1;
  std::filesystem::path path_,reference_path_;
  StrategyIntentConfigV1 config_;
  market_reference::MarketReferenceCutV1 historical_cut_;
  std::optional<market_reference::TrustedMarketReferenceCutV1> current_cut_;
  int descriptor_{-1};
  int owner_pid_{};
  DecisionJournalStatusV1 status_{DecisionJournalStatusV1::IoError};
  std::vector<DurableQuoteDecisionRecordV1> records_;
  std::size_t recovered_records_{};
  bool recovered_{};
  mutable std::shared_ptr<RecoveredQuoteWriterIdentityV1> recovery_writer_;
  std::vector<std::uint8_t> bytes_;
  std::unique_ptr<QuoteIntentEvaluatorV1> evaluator_;
  const bool uses_native_io_;
  bool rollout_required_{};
  std::function<int(int)> sync_;
  std::function<bool(const std::filesystem::path&)> parent_sync_;
  std::function<ssize_t(int,const void*,std::size_t)> write_;
  void recover();
  void fail(DecisionJournalStatusV1 status) noexcept;
  [[nodiscard]] bool path_identity_matches() const noexcept;
  [[nodiscard]] bool bytes_match() const;
  [[nodiscard]] std::optional<TrustedDurableCandidateReceiptV1> mint_candidate_receipt(
      std::size_t index,std::size_t max_prefix_bytes,
      const std::shared_ptr<const RolloutConfirmationCutV1>& approved_rollout) const;
  [[nodiscard]] std::optional<RecoveredQuoteHistoryProofV1> mint_recovered_history_proof(
      std::size_t max_prefix_bytes,
      const std::shared_ptr<const RolloutConfirmationCutV1>& active_rollout) const;
public:
  DurableQuoteDecisionV1(std::filesystem::path path,
      StrategyIntentConfigV1 config,std::filesystem::path reference_path,
      DecisionJournalOpenModeV1 mode,
      std::optional<market_reference::TrustedMarketReferenceCutV1> cut={},
      std::function<int(int)> sync={},
      std::function<bool(const std::filesystem::path&)> parent_sync={},
      std::function<ssize_t(int,const void*,std::size_t)> write={},
      bool require_rollout=false);
  ~DurableQuoteDecisionV1();
  DurableQuoteDecisionV1(const DurableQuoteDecisionV1&)=delete;
  DurableQuoteDecisionV1& operator=(const DurableQuoteDecisionV1&)=delete;
  [[nodiscard]] DecisionJournalStatusV1 status() const noexcept {
    return status_;
  }
  [[nodiscard]] bool healthy() const noexcept;
  [[nodiscard]] bool requires_rollout() const noexcept { return rollout_required_; }
  [[nodiscard]] bool attach_current_cut(
      market_reference::TrustedMarketReferenceCutV1 cut);
  [[nodiscard]] std::size_t size() const noexcept { return records_.size(); }
  [[nodiscard]] std::optional<std::vector<DurableQuoteDecisionRecordV1>>
      verified_prefix() const;
  [[nodiscard]] std::optional<DurableQuoteDecisionRecordV1> record(
      std::size_t index) const;
  [[nodiscard]] std::optional<std::uint32_t> record_frame_crc(
      std::size_t index) const;
  [[nodiscard]] std::optional<DurableCandidateReceiptV1> candidate_receipt(
      std::size_t index) const;
  [[nodiscard]] bool verifies_candidate(
      const DurableCandidateReceiptV1& receipt) const;
  // Call on the journal owner. Only native appends acknowledged by this owner
  // qualify. max_prefix_bytes bounds the exact copied prefix. Inspect recovered
  // records via candidate_receipt().
  [[nodiscard]] std::optional<TrustedDurableCandidateReceiptV1>
  trusted_candidate_receipt(std::size_t index,std::size_t max_prefix_bytes=
      std::numeric_limits<std::size_t>::max()) const;
  [[nodiscard]] std::optional<TrustedDurableQuoteRecordReceiptV1>
  trusted_quote_record_receipt(std::size_t index,std::size_t max_prefix_bytes=
      std::numeric_limits<std::size_t>::max()) const;
  [[nodiscard]] static std::optional<VerifiedDurableQuoteRecordV1>
  read_quote_record_prefix(const std::filesystem::path& path,
      const StrategyIntentConfigV1& config,
      const std::filesystem::path& reference_path,
      const TrustedDurableQuoteRecordReceiptV1& trusted);
  // Storage-side read of a fixed prefix while the writer can append. Requires
  // the expected paths and config. Routing still requires a verified current
  // reference and separate route authorization.
  [[nodiscard]] static std::optional<DurableCandidateReceiptV1>
  read_candidate_prefix(const std::filesystem::path& path,
      const StrategyIntentConfigV1& config,
      const std::filesystem::path& reference_path,
      const TrustedDurableCandidateReceiptV1& trusted);
  // Journal owner only. The cap applies to the header and all recovered frames.
  // Later appends are outside this historical cut.
  [[nodiscard]] std::optional<RecoveredQuoteHistoryProofV1>
  recovered_history_proof(std::size_t max_prefix_bytes) const;
  // Storage-side read of the frozen recovery prefix. Acquires no writer lock.
  [[nodiscard]] static std::optional<RecoveredQuoteHistoryViewV1>
  read_recovered_history_prefix(const std::filesystem::path& path,
      const StrategyIntentConfigV1& config,
      const market_reference::MarketReferenceCutV1& reference,
      const RecoveredQuoteHistoryProofV1& trusted);
  [[nodiscard]] QuoteDecisionV1 evaluate(
      const NormalizedTopOfBookV1& quote,
      std::uint64_t evaluation_time_ns);
};

} // namespace gtrader::strategy_sim

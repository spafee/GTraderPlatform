#pragma once

#include <gtrader/strategy_sim/quote_intent_v1.hpp>

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <sys/types.h>
#include <vector>

namespace gtrader::strategy_sim {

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

// One local, single-writer strategy history for one config and GRF1 cut.
// Recovery permits historical inspection; append needs a matching current
// trusted cut. No feed, route, or venue authority is inferred.
class DurableQuoteDecisionV1 {
  std::filesystem::path path_,reference_path_;
  StrategyIntentConfigV1 config_;
  market_reference::MarketReferenceCutV1 historical_cut_;
  std::optional<market_reference::TrustedMarketReferenceCutV1> current_cut_;
  int descriptor_{-1};
  int owner_pid_{};
  DecisionJournalStatusV1 status_{DecisionJournalStatusV1::IoError};
  std::vector<DurableQuoteDecisionRecordV1> records_;
  std::vector<std::uint8_t> bytes_;
  std::unique_ptr<QuoteIntentEvaluatorV1> evaluator_;
  std::function<int(int)> sync_;
  std::function<bool(const std::filesystem::path&)> parent_sync_;
  std::function<ssize_t(int,const void*,std::size_t)> write_;
  void recover();
  void fail(DecisionJournalStatusV1 status) noexcept;
  [[nodiscard]] bool path_identity_matches() const noexcept;
  [[nodiscard]] bool bytes_match() const;
public:
  DurableQuoteDecisionV1(std::filesystem::path path,
      StrategyIntentConfigV1 config,std::filesystem::path reference_path,
      DecisionJournalOpenModeV1 mode,
      std::optional<market_reference::TrustedMarketReferenceCutV1> cut={},
      std::function<int(int)> sync={},
      std::function<bool(const std::filesystem::path&)> parent_sync={},
      std::function<ssize_t(int,const void*,std::size_t)> write={});
  ~DurableQuoteDecisionV1();
  DurableQuoteDecisionV1(const DurableQuoteDecisionV1&)=delete;
  DurableQuoteDecisionV1& operator=(const DurableQuoteDecisionV1&)=delete;
  [[nodiscard]] DecisionJournalStatusV1 status() const noexcept {
    return status_;
  }
  [[nodiscard]] bool healthy() const noexcept;
  [[nodiscard]] bool attach_current_cut(
      market_reference::TrustedMarketReferenceCutV1 cut);
  [[nodiscard]] std::size_t size() const noexcept { return records_.size(); }
  [[nodiscard]] std::optional<std::vector<DurableQuoteDecisionRecordV1>>
      verified_prefix() const;
  [[nodiscard]] std::optional<DurableQuoteDecisionRecordV1> record(
      std::size_t index) const;
  [[nodiscard]] std::optional<DurableCandidateReceiptV1> candidate_receipt(
      std::size_t index) const;
  [[nodiscard]] bool verifies_candidate(
      const DurableCandidateReceiptV1& receipt) const;
  [[nodiscard]] QuoteDecisionV1 evaluate(
      const NormalizedTopOfBookV1& quote,
      std::uint64_t evaluation_time_ns);
};

} // namespace gtrader::strategy_sim

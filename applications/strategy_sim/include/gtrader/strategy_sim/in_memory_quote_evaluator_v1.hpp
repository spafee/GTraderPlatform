#pragma once

#include <gtrader/contracts/execution_v1.hpp>
#include <gtrader/contracts/market_reference_v1.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace gtrader::strategy_sim {

struct QuoteSourceV1 {
  std::uint64_t tenant{},feed{},partition{},epoch{};
  bool operator==(const QuoteSourceV1&) const = default;
};

// Logical in-process observation. Not a wire format or price authority.
struct NormalizedTopOfBookV1 {
  QuoteSourceV1 source{};
  std::uint64_t sequence{},venue{},instrument{};
  std::uint64_t exchange_time_ns{},receive_time_ns{};
  contracts::TradingDayV1 trading_day{};
  std::int64_t bid_ticks{},ask_ticks{};
  std::uint64_t bid_lots{},ask_lots{};
  bool operator==(const NormalizedTopOfBookV1&) const = default;
};

struct StrategyIntentConfigV1 {
  QuoteSourceV1 source{};
  std::uint64_t account{},book{},venue{},instrument{};
  contracts::Side side{};
  std::int64_t threshold_ticks{};
  std::uint64_t lots{},intent_id_base{},max_sequence{},max_age_ns{};
  bool operator==(const StrategyIntentConfigV1&) const = default;
};

enum class QuoteDecisionStatusV1 {
  Candidate,NoSignal,ReplayCandidate,ReplayNoSignal,Unavailable
};
enum class QuoteDecisionReasonV1 {
  None,InvalidConfig,InvalidReference,StaleReference,InvalidTradingDay,
  SourceMismatch,Gap,Conflict,InvalidBook,Stale,
  TimeRegression,RangeExceeded,Locked,JournalUnavailable
};
struct QuoteDecisionV1 {
  QuoteDecisionStatusV1 status{QuoteDecisionStatusV1::Unavailable};
  QuoteDecisionReasonV1 reason{QuoteDecisionReasonV1::None};
  std::optional<contracts::ExecutionIntentV1> intent;
};

// Process-local deterministic simulation. Errors lock the source until a
// fresh evaluator replays the same contiguous history and evaluation times.
class InMemoryQuoteEvaluatorV1 {
  friend class QuoteIntentEvaluatorV1;
  // Sequence is the one-based index. Source, venue, instrument and calendar
  // are pinned at admission. Dates may vary within that calendar.
  struct Seen {
    std::uint64_t exchange_time_ns{},receive_time_ns{};
    std::int64_t bid_ticks{},ask_ticks{};
    std::uint64_t bid_lots{},ask_lots{};
    std::uint32_t yyyymmdd{};
  };
  static_assert(sizeof(Seen)==56);
  StrategyIntentConfigV1 config_;
  contracts::MarketReferenceV1 reference_;
  bool valid_{},locked_{};
  std::size_t history_limit_{}; // Zero only for a dynamically growing evaluator.
  QuoteDecisionReasonV1 invalid_reason_{QuoteDecisionReasonV1::None};
  std::vector<Seen> seen_;

public:
  InMemoryQuoteEvaluatorV1(StrategyIntentConfigV1 config,
                           contracts::MarketReferenceV1 reference);
  // Call before the first evaluation for a fixed-capacity quote stream.
  // Existing journal users retain their incremental history allocation.
  // An explicit budget bounds this process's replay evidence. It does not
  // alter the global quote/intent range in the signed configuration.
  // Touch at most the requested number of entries before the first quote.
  [[nodiscard]] bool preallocate_history(std::optional<std::size_t> budget={},
                                         std::size_t prefault=0) noexcept;
  [[nodiscard]] std::uint64_t history_limit() const noexcept {
    return history_limit_ ? history_limit_ : config_.max_sequence;
  }
  [[nodiscard]] const contracts::MarketReferenceV1& reference() const noexcept {
    return reference_;
  }
  [[nodiscard]] std::size_t seen_count() const noexcept { return seen_.size(); }
  [[nodiscard]] bool healthy() const noexcept { return valid_ && !locked_; }
  [[nodiscard]] QuoteDecisionV1 evaluate(
      const NormalizedTopOfBookV1& book,
      std::uint64_t evaluation_time_ns);
};

// Only call after QD1 has durably recorded a valid built-in Candidate or
// NoSignal. This derives a logical decision; it carries no route authority.
[[nodiscard]] QuoteDecisionV1 derive_promoted_quote_decision_v1(
    const StrategyIntentConfigV1& config,const NormalizedTopOfBookV1& quote,
    const QuoteDecisionV1& recorded_builtin,bool plugin_signal) noexcept;

} // namespace gtrader::strategy_sim

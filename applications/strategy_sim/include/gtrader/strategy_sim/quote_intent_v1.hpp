#pragma once

#include <gtrader/contracts/execution_v1.hpp>
#include <gtrader/contracts/market_reference_v1.hpp>
#include <gtrader/market_reference/durable_market_reference_v1.hpp>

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
class QuoteIntentEvaluatorV1 {
  struct Seen {
    NormalizedTopOfBookV1 book;
    std::uint64_t evaluation_time_ns{};
    QuoteDecisionV1 decision;
  };
  StrategyIntentConfigV1 config_;
  contracts::MarketReferenceV1 reference_;
  std::optional<market_reference::TrustedMarketReferenceCutV1> reference_cut_;
  bool valid_{},locked_{};
  QuoteDecisionReasonV1 invalid_reason_{QuoteDecisionReasonV1::None};
  std::vector<Seen> seen_;

public:
  QuoteIntentEvaluatorV1(StrategyIntentConfigV1 config,
                         contracts::MarketReferenceV1 reference);
  QuoteIntentEvaluatorV1(StrategyIntentConfigV1 config,
                         market_reference::TrustedMarketReferenceCutV1
                             reference_cut);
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

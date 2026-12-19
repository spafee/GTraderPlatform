#pragma once

#include <gtrader/execution_projection/counter_parent_allocation_v1.hpp>
#include <gtrader/execution_projection/fenced_counter_v1.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gtrader::execution_projection {

class MemorySidecarV1;
class LeasedCounterV1;

// All four normalized responses must cover the same authenticated single
// account, instrument and investment unit. Keep external strings verbatim.
struct CounterAccountV1 {
  std::string broker,investor,unit,exchange,instrument,cash_account,currency,business;
  std::uint64_t trading_day{};
  bool operator==(const CounterAccountV1&) const =default;
};
// Exact cold receipt, independently retained before the first child.
[[nodiscard]] std::string counter_parent_binding_v1(const CounterAccountV1&,
    const CounterStrategyDirectoryV1&,const CounterParentAllocationV1&);

struct CounterClientKeyV1 {
  std::uint64_t front{},session{};
  std::string order_ref;
  auto operator<=>(const CounterClientKeyV1&) const =default;
};
struct CounterOrderRowV1 {
  CounterClientKeyV1 client;
  std::string order_sys_id;
  contracts::Side side{};
  std::int64_t limit_ticks{};
  std::uint64_t lots{},filled{},working{};
  CounterOrderStatusV1 status{};
  bool confirmed{},day_limit_open_speculative{};
};
struct CounterTradeV1 {
  std::string order_sys_id,order_ref,trade_id;
  contracts::Side side{};
  std::uint64_t lots{};
  std::int64_t price_ticks{};
  bool regular_open_speculative{};
  bool operator==(const CounterTradeV1&) const =default;
};
struct CounterPositionV1 {
  std::uint64_t long_today{},short_today{},long_prior{},short_prior{},
      long_frozen{},short_frozen{},used_margin{},frozen_margin{};
};
struct CounterFundsV1 {
  std::uint64_t balance{},available{},current_margin{},frozen_margin{},
      frozen_cash{},frozen_commission{},commission{};
};
// Historical view at the common query cut, in the verified account's
// minor units. The limit ignores order slots, risk limits and send rights.
struct CounterAccountCutV1 {
  CounterAccountV1 account;
  std::uint64_t cut{};
  CounterPositionV1 position;
  CounterFundsV1 funds;
  std::uint64_t cash_only_order_limit{};
};
struct CounterQueryEndV1 {
  std::uint64_t request_id{},cut{};
  bool complete{};
  int error{};
};
// Unique login and trading-day binding of this query set. Reference strings
// are never parsed as integers or used as stand-alone evidence of fencing.
struct CounterLoginV1 {
  std::uint64_t front{},session{},trading_day{};
  std::string broker,maximum_ref;
  bool operator==(const CounterLoginV1&) const =default;
};

struct CounterOpenLotV1 {
  std::string trade_id;
  std::uint64_t lots{};
  std::int64_t price_ticks{};
};

struct CounterSnapshotV1 {
  CounterLoginV1 login;
  // Only required when independently priced lots need reconciliation.
  std::optional<CounterQueryEndV1> detail_end;
  std::vector<CounterOpenLotV1> open_lots;
  CounterAccountV1 account;
  // Order, trade, position, funds. Complete includes every page and delta.
  std::array<CounterQueryEndV1,4> ends{};
  std::vector<CounterOrderRowV1> orders;
  std::vector<CounterTradeV1> trades;
  std::optional<CounterPositionV1> position;
  std::optional<CounterFundsV1> funds;
};

// Independent outbound identity map, one row per possible submit. A nonzero
// cancel ID denotes a second request, independently counted in the proof.
struct CounterRequestV1 {
  CounterClientKeyV1 client;
  std::uint64_t event_id{},order_id{},revision{},reservation_id{},plan_id{},
      quote_sequence{},cancel_request_id{};
};

// The issuer supplies independently observed request coverage. Never
// populate it from the order query being checked. Group by original
// client session and store a second identifier only for attempted cancels.
struct CounterIssuedReferencesV1 {
  using Word=std::uint64_t;
  struct Source {
    Word front{},session{};
    std::vector<Word> references;
  };
  CounterReferenceRangeV1 range;
  std::vector<Source> sources;
  std::map<Word,Word> cancels;
};

// Stronger, explicit broker contract. Covers one original session, all
// submits and fills at the same cut, and no not-yet-visible old requests.
// A point query or the last page of an ordinary query is insufficient.
struct CounterEnumerationV1 {
  CounterReferenceRangeV1 range;
  std::uint64_t front{},session{},cut{},order_request{},trade_request{};
  bool all_submissions{},all_trades{},prior_requests_final{};
  std::map<std::uint64_t,std::uint64_t> cancels;
};

// Final rejection of a specific cancel attempt at the authority's account
// and cut. An order status or a missing response cannot supply this proof.
struct CounterCancelRejectionV1 {
  CounterClientKeyV1 client;
  std::string order_sys_id;
};

// Chosen by the issuer before trading. Explicit retains the original rule
// for all keys longer than eight bytes, including all-digit identifiers.
enum class CounterTradeIdRuleV1 : std::uint8_t { Explicit,Decimal9To16 };

// For Decimal9To16 adapters. Zero means the ordinary short/explicit rule
// still applies. The leading 1 preserves length, including leading zeroes.
[[nodiscard]] constexpr std::uint64_t counter_decimal_trade_id_v1(
    std::string_view key) noexcept {
  if (key.size()<9 || key.size()>16) return 0;
  std::uint64_t value=1;
  for (const auto c:key) {
    if (c<'0' || c>'9') return 0;
    value=value*10+(c-'0');
  }
  // value < 2^55. Leave an internal zero byte (impossible in a raw
  // short key) and a nonzero last byte (impossible in an explicit ID).
  return ((value>>7)<<16)|((value&127)+1);
}

// A single-use simulated handoff attested by the independent authority.
// The issuer must keep it alive and immutable throughout the attempt.
struct CounterAuthorityV1 {
  MemoryScopeV1 scope;
  CounterAccountV1 account;
  strategy_sim::StrategyIntentConfigV1 strategy;
  contracts::MarketReferenceV1 reference;
  CounterLoginV1 login;
  std::uint64_t detail_request{};
  // Explicit cutoff evidence for responsibilities outside this model.
  // Nonzero parents require a fully bound allocation plan.
  std::optional<std::uint64_t> parent_orders,unsettled_adjustments,missing_originals;
  // The authority owns the mapping at the same cut. Never join a separate
  // caller-supplied vector just because the number of rows is the same.
  std::vector<CounterRequestV1> requests;
  // Alternative to requests, never combined with it.
  std::optional<CounterIssuedReferencesV1> numbered;
  // Alternative to both lists, never inferred from a missing list.
  std::optional<CounterEnumerationV1> enumerated;
  // Independently installed before trading. Required for interleaved numbers.
  std::shared_ptr<const CounterStrategyDirectoryV1> strategy_directory;
  // Exact receipt retained by the issuer before the first order. Do not
  // generate this from the candidate recovery configuration or venue rows.
  std::string issued_strategy_binding;
  std::shared_ptr<const CounterParentAllocationV1> parent_allocation;
  std::string issued_parent_binding;
  // One independently retained scope per batch, even if trade IDs repeat
  // across accounts or days. No batch is needed for divisible executions.
  struct SplitBatch {
    std::string parent_binding;
    std::uint64_t cut{};
    std::vector<CounterParentAllocationV1::Evidence> fills;
  };
  std::optional<SplitBatch> parent_fills;
  // Independent strategy/OMS mandate for this cut and replacement sender.
  // Only the original child slots in [first_slot,end_slot) are executable.
  // An empty interval permits protection of working orders only. A plan,
  // a query result or remaining demand alone never grants dispatch rights.
  struct ParentContinuation {
    std::string parent_binding;
    strategy_sim::StrategyIntentConfigV1 strategy;
    std::uint64_t cut{},exclusive_epoch{},last_quote{},quote_barrier{},first_slot{},end_slot{};
  };
  std::optional<ParentContinuation> parent_continuation;
  // The issuer re-attests the whole set at each cut, including unchanged
  // final decisions. Never relabel a prior response at observation time.
  struct CancelRejectionBatch {
    CounterAccountV1 account;
    std::uint64_t cut{};
    bool complete{};
    std::map<std::uint64_t,CounterCancelRejectionV1> by_request;
  };
  std::optional<CancelRejectionBatch> final_cancel_rejections;
  std::uint64_t cut{},retired_epoch{},exclusive_epoch{},config_version{};
  std::array<std::uint64_t,4> query_requests{};
  // Independent mappings for exactly the 9..20 byte keys not encoded by rule.
  CounterTradeIdRuleV1 trade_id_rule{CounterTradeIdRuleV1::Explicit};
  std::map<std::string,std::uint64_t> extended_trade_ids;
  bool old_sender_isolated{},exclusive{},final_cut{};
  std::uint64_t request_count{},order_count{},trade_count{},last_quote{},quote_barrier{};
  // For dispatch, the independent issuer must supply a nonzero lower
  // bound on the receiver clock for this account, cut and sender change.
  // Use the revoked receiver's observation or a trusted time sampled
  // after isolation in the same clock domain. Never infer it from quotes.
  std::uint64_t receiver_barrier_ns{};
  // A known minimum for this machine's journal still requires that file.
  // A count alone cannot certify its contents when issuing a new permit.
  std::optional<std::uint64_t> minimum_local_delivery;
  // Independent archive at the handoff. The issuer attests the count
  // separately from the borrowed, immutable, ordered records. A missing
  // archive is allowed only when no independent confirmation is claimed.
  // Never construct this from the candidate local file or the new query.
  struct DeliveryArchive {
    MemoryScopeV1 scope;
    CounterAccountV1 account;
    std::uint64_t retired_epoch{},through{};
    std::span<const MemoryRouteFactV1> facts;
  };
  std::optional<DeliveryArchive> confirmed_delivery;
  // Independent evidence at this same account cut. The local lease term
  // is separate from the sender epochs and from the report stream epoch.
  // A closed prior stream includes all reports through the query barrier.
  struct ReceiverRestart {
    std::uint64_t device{},inode{},deployment_id{},previous_term{},owner{};
    bool previous_reports_closed{};
  };
  std::optional<ReceiverRestart> receiver_restart;
  std::uint64_t max_lots{},margin_per_lot{};
  // The issuer pins the prior settlement and its last included adjustment.
  // Zero explicitly covers an empty adjustment stream. The settlement
  // service supplies a final balance, never a delta for trading to apply.
  struct SettlementCut {
    std::uint64_t closed_day{},batch{};
    std::optional<std::uint64_t> adjusted_through;
    bool operator==(const SettlementCut&) const=default;
  };
  SettlementCut required_settlement;
  struct Opening {
    CounterAccountV1 account;
    SettlementCut coverage;
    std::optional<std::uint64_t> balance;
    bool final{},flat{};
  };
  Opening opening;
  std::optional<std::uint64_t> fee_per_lot;
private:
  friend class CounterRecoveryV1;
  std::atomic_flag claimed_{};
};

// Independent originals for a replacement controller at a closed account
// cut. No borrowed query rows or local-path pointers may survive here.
struct CounterControllerCutV1 {
  MemoryScopeV1 scope;
  CounterAccountV1 account;
  std::uint64_t retired_epoch{},cut{},last_quote{},quote_barrier{},receiver_ns{};
  std::string strategy_binding,parent_binding;
  // An explicit empty prefix differs from unknown. Pin every original row.
  std::optional<std::vector<MemoryRouteFactV1>> confirmed;
  struct Split {
    CounterTradeV1 trade;
    std::vector<CounterParentAllocationV1::Share> shares;
  };
  std::map<std::string,Split> nonproportional;
};

// One cold-start authority per simulated scope, held across handoffs.
// Only the independent issuer knows the last outbound grant. The report
// stream's epoch may remain fixed through multiple sender replacements.
class CounterSendFenceV1 {
  friend class CounterRecoveryV1;
  std::mutex lock_;
  const MemoryScopeV1 scope_;
  struct Grant;
  std::uint64_t last_;
  std::shared_ptr<Grant> current_;
public:
  // Require an explicit choice. An absent replacement receipt cannot
  // accidentally select the original issuer's bootstrap policy.
  struct OriginalIssuer {};
  struct RebuiltIssuer { std::optional<CounterControllerCutV1> retained; };
  CounterSendFenceV1(MemoryScopeV1 scope,std::uint64_t last_sender,OriginalIssuer)
      :scope_(scope),last_(last_sender) {}
  CounterSendFenceV1(MemoryScopeV1 scope,std::uint64_t last_sender,RebuiltIssuer source)
      :scope_(scope),last_(last_sender),rebuild_(std::move(source)) {}
private:
  std::optional<RebuiltIssuer> rebuild_;
};

class CounterRecoveryV1 {
  CounterAuthorityV1& authority_;
  CounterSendFenceV1* sender_{};
  MemoryReceiverPermitV1 permit_;
  std::optional<FencedCounterV1::Channel> channel_;
  std::uint64_t owner_id_{};
  using Allocation=CounterParentAllocationV1;
  std::shared_ptr<const Allocation::Projection> projection_;
  std::shared_ptr<const Allocation> parents_;
  Allocation::ExactPartials exact_partials_;
  struct Assignment { std::string venue; CounterStrategyInstanceV1 strategy; std::uint64_t slot; };
  std::map<CounterClientKeyV1,Assignment> assignments_;
  struct ByTradeId {
    bool operator()(const CounterTradeV1& a,const CounterTradeV1& b) const noexcept {
      return a.trade_id<b.trade_id;
    }
  };
  struct Fill {
    MemoryRouteFactV1 fact;
    const Assignment* assignment{};
  };
  CounterAccountCutV1 cut_;
  // Own the unchanged query row once. Identity selects the candidate,
  // then find_fill checks every field before any replay or allocation.
  std::map<CounterTradeV1,Fill,ByTradeId> fills_;
  [[nodiscard]] const Fill* find_fill(const CounterTradeV1&) const noexcept;
  std::atomic<bool> ready_{};
public:
  explicit CounterRecoveryV1(CounterAuthorityV1& authority) :authority_(authority) {}
  // This overload requires a new endpoint at restore. For an independent
  // snapshot use the authority-only overload, which cannot issue a permit
  // or consume a sender generation.
  CounterRecoveryV1(CounterAuthorityV1& authority,CounterSendFenceV1& sender)
      :authority_(authority),sender_(&sender) {}
  // A missing file is a caller-declared absence of local evidence. An
  // existing but invalid sidecar must be passed through and will fail.
  // A separately confirmed archive can seed pending work on a fresh disk,
  // but cannot fulfill a mandatory local minimum or erase a conflict.
  // A leased restart uses the receiver's sole private venue. Never supply
  // a second gateway or omit the receiver when the proof requires it.
  [[nodiscard]] MemoryRecoveryV1 restore(InMemoryExecutionV1& owner,
      const CounterSnapshotV1& snapshot,MemorySidecarV1* local=nullptr,
      SimulatedCounterV1* new_gateway=nullptr,LeasedCounterV1* receiver=nullptr) noexcept;
  // For the trusted controller only. Valid for this recovery's lifetime.
  // Never attach an old connection to this channel.
  [[nodiscard]] const FencedCounterV1::Channel* recovered_channel() const noexcept {
    return ready_.load() && channel_ ? &*channel_ : nullptr;
  }
  // Only a successful, explicitly connected recovery has a receiver permit.
  [[nodiscard]] MemoryReceiverPermitV1 receiver_permit() const noexcept {
    return ready_.load() ? permit_ : MemoryReceiverPermitV1{};
  }
  // Only for trades claimed at or below the verified cut. Unavailable does
  // not acknowledge a dispute. Retain the input and retry with the owner
  // responsible after the handoff. Exact duplicates add no new evidence.
  [[nodiscard]] InMemoryExecutionStatusV1 replay_fill(InMemoryExecutionV1& owner,
      const CounterAccountV1& account,const CounterTradeV1& trade) const noexcept;
  // Read-only after successful recovery. Valid for this object's lifetime,
  // including after later activity. Never use this as a live balance or permit.
  [[nodiscard]] const CounterAccountCutV1* account_cut(const CounterAccountV1&) const noexcept;
  // Only return the attribution of a row in this verified cut. A pooled
  // route never masquerades as the sole economic owner. Returned views live
  // as long as this recovery object, independent of the original proof.
  [[nodiscard]] const CounterParentAllocationV1::State* parent_state(
      const CounterAccountV1&,std::uint64_t parent_id) const noexcept;
  [[nodiscard]] std::span<const CounterParentAllocationV1::Share> allocations_for_order(
      const CounterAccountV1&,const CounterClientKeyV1&,const std::string& order_sys_id) const noexcept;
  [[nodiscard]] std::span<const CounterParentAllocationV1::Share> allocations_for_trade(
      const CounterAccountV1&,const CounterTradeV1&) const noexcept;
  [[nodiscard]] std::optional<CounterStrategyInstanceV1> strategy_for_order(
      const CounterAccountV1&,const CounterClientKeyV1&,const std::string& order_sys_id) const noexcept;
  [[nodiscard]] std::optional<CounterStrategyInstanceV1> strategy_for_trade(
      const CounterAccountV1&,const CounterTradeV1&) const noexcept;
  [[nodiscard]] std::optional<MemoryRouteFactV1> known_fill(
      const CounterAccountV1& account,const CounterTradeV1& trade) const noexcept;
};
} // namespace gtrader::execution_projection

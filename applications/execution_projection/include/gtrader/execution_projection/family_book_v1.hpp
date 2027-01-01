#pragma once

#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <span>

namespace gtrader::execution_projection {

// Thread-affine private simulation. An invalid transition permanently
// isolates this instance. Only a successful call publishes a receipt.
class ContinuousTradingV1::FamilyBook final {
  using I=std::int64_t;
  struct State;
  std::unique_ptr<State> state_;
public:
  static constexpr U capacity=256;
  struct Usage { U gross{},day{}; };
  struct Instruction {
    U batch{1};
    U max_order{},max_gross{},max_day{};
    U closing{},hedge{},multiplier{}; // hedge: 0 speculation, 1 hedge, 2 arbitrage
    I value{};
    U row{},account{},trader{},venue{},instrument{},route{},counter_version{},mandate{},revision{},fund_version{};
    U sell{},lots{},filled{},cancel{};
    I ticks{},available{},margin{},fee{},filled_margin{},filled_fee{};
    U overnight{}; // Opening intent only. No automatic transfer to a new day.
  };

  struct Result {
    U status{},token{},executed{},cancelled{},working{};
    Usage before{};
    I account{},family{},position{},released{},pnl{};
  };

  struct Report {
    U serial{},account{},trader{},instrument{},phase{},filled{};
    I margin{},fee{};
  };
  struct Update { U account{},prior{},version{}; I before{},base{},remaining{}; };
  struct Snapshot {
    U master{},seen{},version{},admitted{};
    I remaining{};
    U working{},gross{},day{};
  };
  struct Balance { U account,version; I opening,remaining; };
  struct Scope {
    U account,instrument,working,confirmed,gross,day;
    I position;
    U overnight{};
  };
  struct Outstanding {
    U serial,account,trader,instrument,route,version,filled,working,pending;
    I margin,fee;
    U overnight{};
  };
  // Cold registration before the first observation for each strategy. Existing funds stay pinned.
  struct Strategy {
    U id{};
    strategy_sim::StrategyIntentConfigV1 config;
    contracts::MarketReferenceV1 reference;
    I available{};
    U fund_version{};
    bool conditional{}; // First matching quote consumes the attempt, including a risk refusal.
  };
  struct Observation {
    U strategy{},evaluated{},now{},version{},status{},token{};
    strategy_sim::NormalizedTopOfBookV1 quote;
    Instruction terms;
  };
  // Remaining fills in execution order. A nonzero claim is the public
  // serial of a working close, including a pending cancellation.
  struct Parcel {
    U account,instrument,route,version,hedge,sell,multiplier,lots,claim;
    I value,margin;
    U overnight;
    bool operator==(const Parcel&) const = default;
  };
  struct SettlementKey {
    U master{},venue{},version{};
    contracts::TradingDayV1 day{};
    bool operator==(const SettlementKey&) const = default;
  };
  struct SettlementCut {
    SettlementKey key;
    std::vector<Parcel> parcels;
  };
  struct Mark {
    Parcel original;
    I unit_value{},margin_per_lot{},pnl{};
    bool operator==(const Mark&) const = default;
  };
  struct Publication {
    SettlementKey key;
    U revision{},owner_version{};
    bool operator==(const Publication&) const = default;
  };
  struct Checkpoint {
    Snapshot cut;
    std::vector<Balance> balances;
    std::vector<Scope> scopes;
    std::vector<Outstanding> orders;
    std::vector<Strategy> strategies;
    std::vector<Observation> observations;
    std::vector<Parcel> parcels;
    std::vector<Publication> publications;
  };
  // Owner control operations, never called inside admission. The trusted
  // controller supplies the calendar and externally approved settlement.
  // This does not grant overnight permission or change the trading date.
  [[nodiscard]] std::optional<SettlementCut> cutoff(const SettlementKey&);
  [[nodiscard]] std::optional<Publication> publish(const SettlementKey&,U revision,std::span<const Mark>);
  // Cold owner-only read. Does not advance the version or grant admission.
  [[nodiscard]] std::optional<Checkpoint> checkpoint(U master) const;
  struct Confirmation { U route{},version{}; Result result{}; };

  explicit FamilyBook(bool stream=true,bool extended=true);
  ~FamilyBook();
  FamilyBook(const FamilyBook&)=delete;
  FamilyBook& operator=(const FamilyBook&)=delete;
  [[nodiscard]] std::optional<Snapshot> snapshot() const;
  [[nodiscard]] bool admit(U master,I opening,std::span<const Instruction>,std::span<Result>);
  // Trusted controller supplies current priced terms, never a signal or fill.
  [[nodiscard]] bool bind(U master,I opening,contracts::TradingDayV1,std::span<const Strategy>);
  [[nodiscard]] BusinessStepV1 quote(U master,U strategy,const strategy_sim::NormalizedTopOfBookV1&,
                                     U evaluated,U now,const Instruction& terms,Result&,bool conditional=false);
  [[nodiscard]] bool report(U master,const Report&,Confirmation&);
  [[nodiscard]] bool allocate(U master,std::span<Update>);
};
} // namespace gtrader::execution_projection

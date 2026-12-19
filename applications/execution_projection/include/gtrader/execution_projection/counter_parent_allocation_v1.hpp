#pragma once

#include <gtrader/execution_projection/counter_strategy_directory_v1.hpp>

#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace gtrader::execution_projection {

struct CounterTradeV1;

// One independently issued plan for a single account and reference directory.
// The issuer retains the binding together with that scope before any dispatch.
// A child has one submitting route but may serve multiple strategy owners.
class CounterParentAllocationV1 {
public:
  using Word=std::uint64_t;
  struct Parent {
    Word parent_id{};
    CounterStrategyInstanceV1 owner{};
    Word target_lots{};
    bool operator==(const Parent&) const=default;
  };
  struct Share {
    Word parent_id{},lots{};
    bool operator==(const Share&) const=default;
  };
  struct Child {
    Word slot{}; // Zero-based order slot, never the row number in a query.
    CounterStrategyInstanceV1 route{};
    std::vector<Share> shares;
    Word count{1}; // Identical consecutive children, each with the listed shares.
    bool operator==(const Child&) const=default;
  };
  // Independent evidence for an indivisible execution. The entire original
  // trade must match. Duplicate or unused evidence is never silently ignored.
  struct Evidence {
    std::shared_ptr<const CounterTradeV1> trade;
    std::vector<Share> shares;
  };
  // Already reconciled account and order keys, within a single original session.
  struct Order {
    Word slot{};
    CounterStrategyInstanceV1 route{};
    Word lots{},filled{},working{};
    CounterOrderStatusV1 status{};
    std::string order_ref,order_sys_id;
  };
  struct State {
    Parent parent;
    // Remaining = target - filled - working. No authority to resume a parent.
    Word filled{},working{},remaining{};
    bool operator==(const State&) const=default;
  };
  struct Projection {
    std::map<Word,State> parents;
    std::map<std::string,std::vector<Share>> trades;
    bool operator==(const Projection&) const=default;
  };

  CounterParentAllocationV1(const CounterParentAllocationV1&)=delete;
  CounterParentAllocationV1& operator=(const CounterParentAllocationV1&)=delete;
  bool operator==(const CounterParentAllocationV1&) const=default;
  // Cold only. Parent IDs, child slots and each share list must already
  // be strictly increasing. All planned children must fit their targets.
  [[nodiscard]] static std::shared_ptr<const CounterParentAllocationV1> make(
      std::span<const Parent>,std::span<const Child>);
  [[nodiscard]] std::string binding() const;
  // The final receiver checks membership and slot bounds at provisioning.
  // A gateway with a fixed order quantity also checks that quantity.
  [[nodiscard]] bool fits(const CounterStrategyDirectoryV1&,
                          std::optional<Word> lots=std::nullopt) const noexcept;
  // The direct receiver has a directory but no strategy object. All
  // children must be compatible with the same fixed-size recovery rule.
  [[nodiscard]] bool fits_fixed_orders(const CounterStrategyDirectoryV1& directory) const noexcept {
    return fits(directory,children_.front().lots);
  }
  [[nodiscard]] std::size_t parent_count() const noexcept { return parents_.size(); }
  // Bounded lookup in immutable memory. The returned record describes the
  // entire run. Its slot is the first slot, not necessarily the queried slot.
  [[nodiscard]] const Child* child(Word slot) const noexcept;
  [[nodiscard]] bool allows(Word slot,CounterStrategyInstanceV1 route,Word lots) const noexcept;

  // Only mixed, partially filled working children need a private balance
  // per share. The owner consumes these preallocated entries after takeover.
  using Working=std::map<Word,std::vector<Word>>;
  // Cold projection. Exact proportional fills require no evidence.
  // Resolve other unproved fills only when the same child's remaining caps
  // force every individual allocation, including any unfilled quantity.
  // An unsubmitted slot contributes neither a fill nor a working reservation.
  [[nodiscard]] std::optional<Projection> project(std::span<const Order>,
      std::span<const CounterTradeV1>,std::span<const Evidence> evidence={},
      Working* working=nullptr) const;
  // Owner only, after applying a new, non-duplicate execution. A false
  // result stops new risk until a fresh cut supplies the missing evidence.
  [[nodiscard]] bool attribute(Word slot,Word lots,Working&) const noexcept;
private:
  friend class CounterRecoveryV1;
  friend class FencedCounterV1;
  // During recovery the sealed plan identifies a whole fill. Only exact
  // partials need a shared result per (first slot of run, fill quantity).
  using ExactPartials=std::map<std::pair<Word,Word>,std::vector<Share>>;
  [[nodiscard]] std::optional<Projection> project_impl(std::span<const Order>,
      std::span<const CounterTradeV1>,std::span<const Evidence>,Working*,ExactPartials*) const;
  [[nodiscard]] bool exact_fill(Word slot,Word lots) const noexcept;
  struct IssuedChild {
    Child terms;
    Word lots,step; // Smallest positive execution with integral shares.
    bool exact(Word amount) const noexcept { return amount && amount<=lots && amount%step==0; }
    Word portion(const Share& share,Word amount) const noexcept {
      // Only for exact amounts. Divide first so the product fits the share.
      return (share.lots/(lots/step))*(amount/step);
    }
    bool operator==(const IssuedChild&) const=default;
  };
  std::vector<Parent> parents_;
  std::vector<IssuedChild> children_;
  CounterParentAllocationV1(std::span<const Parent>,std::vector<IssuedChild>);
  [[nodiscard]] const IssuedChild* find(Word slot) const noexcept;
};

} // namespace gtrader::execution_projection

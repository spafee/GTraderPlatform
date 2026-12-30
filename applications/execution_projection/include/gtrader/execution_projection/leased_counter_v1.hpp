#pragma once

#include <gtrader/execution_projection/fenced_counter_v1.hpp>
#include <gtrader/execution_projection/counter_parent_allocation_v1.hpp>
#include <gtrader/runtime/simulated_receiver_lease_v1.hpp>

#include <array>
#include <functional>
#include <string>
#include <thread>

namespace gtrader::execution_projection {

struct CounterAuthorityV1;
struct LeasedCounterConfigV1 {
  std::filesystem::path path;
  MemoryScopeV1 scope;
  std::uint64_t max_lots{},deployment_id{};
  // Same immutable terms as the strategy producing the commands and
  // the independent authority reconstructing them on restart.
  strategy_sim::StrategyIntentConfigV1 strategy;
  std::shared_ptr<const CounterStrategyDirectoryV1> directory;
  std::shared_ptr<const CounterParentAllocationV1> parents{};
  // Optional cold witness, provisioned independently of the archive. The
  // trusted adapter must match the complete reply on a bounded exchange.
  // ID, device, inode, deployment, term, owner, quote, feed and receiver clocks.
  using Request=std::array<std::uint64_t,9>;
  std::uint64_t witness_id{};
  std::function<bool(const Request&)> confirm{};
  // Replacement host only. The independent coordinator has fenced the
  // original host and pinned the retired global term to this fresh lease.
  // The first channel requires a complete account recovery and a witness.
  std::uint64_t retired_host_term{};
  // Retained by the trusted coordinator before loss, never learned from
  // the replacement's account query or configuration.
  std::string original_terms{};
};

// Offline local-host authority. A single controller provides independently
// verified account, quote and strategy coverage before each activation.
// All command paths in this scope must use the same provisioned anchor.
class LeasedCounterV1 {
  using Word=std::uint64_t;
public:
  using Anchor=runtime::SimulatedLeaseAnchorV1;
  using Channel=FencedCounterV1::Channel;
  using Cut=FencedCounterV1::Cut;
  [[nodiscard]] static std::string migration_terms(const LeasedCounterConfigV1&);
  [[nodiscard]] static std::optional<Anchor> provision(const LeasedCounterConfigV1&) noexcept;
  LeasedCounterV1(const LeasedCounterConfigV1&,Anchor,std::size_t orders,std::size_t facts);

  // The constructing thread may continue only from a grant this receiver
  // observed in full. A sync failure cannot establish continuity.
  [[nodiscard]] std::optional<Cut> cut() noexcept;
  [[nodiscard]] std::optional<Channel> activate(const Cut&,Word expected_term,Word owner,
      Word last_quote,Word quote_barrier,std::function<int(int)> sync_hook={}) noexcept;
  // Independent, trusted evidence for this anchor and retired term. The
  // closed cut covers all prior requests, not just current net exposure.
  // The issuer supplies the original directory receipt and the quote
  // sequence at its verified feed barrier. The issuer must also certify
  // the cutoff time across processes. The local lease tracks sequence only.
  struct EmptyRecovery {
    Anchor anchor;
    Word deployment_id{},previous_term{},quote_barrier{};
    std::optional<Word> last_quote; // Explicit zero is distinct from an unknown tail.
    std::string issued_strategy_binding;
    bool old_sender_isolated{},final_cut{},empty_account{};
    bool no_submissions{},no_working_orders{},no_trades{},no_in_flight{};
    // Trusted receiver clock after isolating the old sender. This can be
    // later than the feed cutoff even when no order was ever submitted.
    Word receiver_barrier_ns{};
  };
  [[nodiscard]] std::optional<Channel> recover_empty(const Cut&,const EmptyRecovery&,
                                                      Word owner) noexcept;
  [[nodiscard]] bool revoke(const Channel&) noexcept;
  // Only Applied publishes a reference. Cancel must use the same origin.
  [[nodiscard]] CounterDispatchV1 try_command(const Channel&,Word claimed_term,
      const MemoryScopeV1&,const MemoryRouteFactV1&,Word original,Word& reference,
      const MemoryDispatchTimeV1& timing,Word now_ns) noexcept;
  [[nodiscard]] CounterDispatchV1 try_report(const MemoryScopeV1&,
                                             const MemoryRouteFactV1&) noexcept;
  // Nonempty restart only. Bind the normalized report stream and consume
  // commands on one trusted thread. Raw command submission stays disabled.
  [[nodiscard]] bool bind_receiver(MemoryReceiverPermitV1 permit) noexcept;
  [[nodiscard]] CounterDispatchV1 try_receive(const Channel&,Word claimed_term,Word now_ns,
      MemoryRouteFactV1& command,Word& reference) noexcept;
private:
  friend class CounterRecoveryV1;
  [[nodiscard]] SimulatedCounterV1* prepare(const CounterAuthorityV1&) noexcept;
  [[nodiscard]] std::optional<Channel> recover(const CounterAuthorityV1&) noexcept;
  const std::filesystem::path path_;
  const Anchor anchor_;
  const Word deployment_id_;
  const std::string binding_;
  const Word witness_id_,retired_host_term_;
  const std::function<bool(const LeasedCounterConfigV1::Request&)> confirm_;
  const strategy_sim::StrategyIntentConfigV1 strategy_;
  const std::shared_ptr<const CounterStrategyDirectoryV1> directory_;
  const std::shared_ptr<const CounterParentAllocationV1> parents_;
  std::vector<Word> references_;
  const std::thread::id controller_;
  const Word generation_;
  Word observed_term_{};    // Last locally acquired term with all required confirmations.
  Word observed_barrier_{}; // Feed cutoff of the last acquired lease, even if unconfirmed.
  // A trusted clock observation survives even a failed lease acquisition.
  Word observed_receiver_ns_{};
  // Stop all callers before destruction. The private receiver is destroyed
  // before its lease closes, including when the activation response was lost.
  runtime::SimulatedReceiverLeaseV1 lease_;
  FencedCounterV1 end_;
  [[nodiscard]] bool local() const noexcept;
  [[nodiscard]] bool control() const noexcept;
  [[nodiscard]] Word* matching_reference(const MemoryRouteFactV1&,Word original,
      const MemoryDispatchTimeV1&) noexcept;
  [[nodiscard]] std::optional<Channel> grant(const Cut&,Word expected,Word owner,
      Word last_quote,Word barrier,std::function<int(int)> sync_hook,
      Word receiver_barrier_ns=0) noexcept;
};

} // namespace gtrader::execution_projection

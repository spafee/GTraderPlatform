#include <gtrader/execution_projection/leased_counter_v1.hpp>
#include <gtrader/contracts/market_reference_v1.hpp>
#include <gtrader/execution_projection/counter_recovery_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <atomic>
#include <pthread.h>

namespace gtrader::execution_projection {
namespace {
using Word=std::uint64_t;
// Register once during cold construction. A forked child cannot dispatch
// through copied endpoints, even if it inherits an open lease descriptor.
std::atomic<Word> generation{1};
static_assert(std::atomic<Word>::is_always_lock_free);
void after_fork() noexcept {
  const auto prior=generation.load(std::memory_order_relaxed);
  if (prior) generation.store(prior+1,std::memory_order_relaxed);
}
Word local_generation() {
  static const bool registered=::pthread_atfork(nullptr,nullptr,after_fork)==0;
  return registered ? generation.load(std::memory_order_relaxed) : 0;
}

// Fixed-width, big-endian fields followed by the complete variable-length
// mapping. No hash, struct padding or C-string truncation selects a scope.
std::string binding(const LeasedCounterConfigV1& config,bool portable=false) {
  const auto& s=config.scope;
  if (!config.directory || config.directory->range().scope!=s || s.trading_day>UINT32_MAX ||
      !contracts::TradingDayV1{1,1,static_cast<std::uint32_t>(s.trading_day)}.valid()) return {};
  const auto& c=config.strategy;
  if (c.source!=strategy_sim::QuoteSourceV1{s.tenant_id,s.feed_id,s.feed_partition,s.feed_epoch} ||
      c.account!=s.account_id || c.book!=s.book_id || c.venue!=s.venue_id ||
      c.instrument!=s.instrument_id || c.max_sequence!=config.directory->range().max_quote ||
      (c.side!=contracts::Side::Buy && c.side!=contracts::Side::Sell) || c.threshold_ticks<=0 ||
      c.max_sequence>UINT64_MAX-c.intent_id_base) return {};
  // The scope and directory already encode source, account and max sequence.
  // A previous GLC1 receipt cannot establish the missing strategy terms.
  if (bool(config.witness_id)!=bool(config.confirm)) return {};
  if (config.retired_host_term && (!config.witness_id || config.retired_host_term==UINT64_MAX))
    return {};
  if (!portable && config.retired_host_term &&
      (config.original_terms.empty() || config.original_terms!=binding(config,true))) return {};
  if (!config.deployment_id) return {};
  std::string key=portable ? "GTM1" : config.retired_host_term ? "GLC4" :
                  config.witness_id ? "GLC3" : "GLC2";
  if (!portable && config.retired_host_term)
    for (int shift=56;shift>=0;shift-=8)
      key.push_back(static_cast<char>(config.retired_host_term>>shift));
  if (config.witness_id)
    for (int shift=56;shift>=0;shift-=8) key.push_back(static_cast<char>(config.witness_id>>shift));
  for (const Word field:{s.tenant_id,s.account_id,s.venue_id,s.instrument_id,s.venue_session_id,
                         s.producer_id,s.partition_key,s.epoch,s.trading_day,s.book_id,s.feed_id,
                         s.feed_partition,s.feed_epoch,config.max_lots,portable ? Word{1} : config.deployment_id,
                         Word(c.side),Word(c.threshold_ticks),c.lots,c.intent_id_base,c.max_age_ns}) {
    if (!field) return {};
    for (int shift=56;shift>=0;shift-=8) key.push_back(static_cast<char>(field>>shift));
  }
  if (config.directory->range().pooled!=bool(config.parents) ||
      (config.parents && !config.parents->fits(*config.directory,c.lots))) return {};
  key.append(config.directory->binding());
  if (config.parents) key.append(config.parents->binding());
  return key;
}
} // namespace

std::string LeasedCounterV1::migration_terms(const LeasedCounterConfigV1& config) {
  if (!config.witness_id || runtime::HotPathIoScopeV1::active()) return {};
  return binding(config,true);
}

std::optional<LeasedCounterV1::Anchor> LeasedCounterV1::provision(
    const LeasedCounterConfigV1& config) noexcept try {
  if (runtime::HotPathIoScopeV1::active()) return {};
  return runtime::SimulatedReceiverLeaseV1::provision(config.path,binding(config));
} catch (...) { return {}; }

LeasedCounterV1::LeasedCounterV1(const LeasedCounterConfigV1& config,Anchor id,
                                 std::size_t orders,std::size_t facts)
    :path_(config.path),anchor_(id),deployment_id_(config.deployment_id),binding_(binding(config)),
     witness_id_(config.witness_id),retired_host_term_(config.retired_host_term),
     confirm_(config.confirm),
     strategy_(config.strategy),directory_(config.directory),parents_(config.parents),
     references_(directory_ ? directory_->range().slots : 0),
     controller_(std::this_thread::get_id()),generation_(local_generation()),
     end_(config.scope,config.max_lots,orders,facts) {}

bool LeasedCounterV1::local() const noexcept {
  return generation_ && generation_==generation.load(std::memory_order_relaxed);
}

bool LeasedCounterV1::control() const noexcept {
  return local() && !runtime::HotPathIoScopeV1::active() && !binding_.empty() &&
         controller_==std::this_thread::get_id();
}

std::optional<LeasedCounterV1::Cut> LeasedCounterV1::cut() noexcept {
  if (!control()) return {};
  return end_.cut();
}

std::optional<LeasedCounterV1::Channel> LeasedCounterV1::activate(const Cut& verified,
    Word expected,Word owner,Word last_quote,Word barrier,std::function<int(int)> sync_hook) noexcept {
  if (!control() || expected!=observed_term_ || end_.venue_.gateway_) return {};
  return grant(verified,expected,owner,last_quote,barrier,std::move(sync_hook));
}

std::optional<LeasedCounterV1::Channel> LeasedCounterV1::recover_empty(const Cut& verified,
    const EmptyRecovery& proof,Word owner) noexcept try {
  if (!control() || proof.anchor!=anchor_ || proof.deployment_id!=deployment_id_ ||
      proof.previous_term<=observed_term_ ||
      verified.orders || verified.facts || verified.position || verified.reserved ||
      !proof.old_sender_isolated || !proof.final_cut || !proof.empty_account ||
      !proof.no_submissions || !proof.no_working_orders || !proof.no_trades ||
      !proof.no_in_flight || !proof.quote_barrier || !proof.last_quote || !proof.receiver_barrier_ns ||
      proof.issued_strategy_binding!=directory_->binding()) return {};
  return grant(verified,proof.previous_term,owner,*proof.last_quote,proof.quote_barrier,{},
               proof.receiver_barrier_ns);
} catch (...) { return {}; }

// Only the receiver's own blank venue may hold a reconciled gateway.
// connect_gateway checks the full order and report capacities before use.
SimulatedCounterV1* LeasedCounterV1::prepare(const CounterAuthorityV1& a) noexcept {
  if (!control() || observed_term_ || !a.receiver_restart || !a.strategy_directory ||
      bool(parents_)!=bool(a.parent_allocation) || (parents_ && *parents_!=*a.parent_allocation) ||
      strategy_!=a.strategy || *directory_!=*a.strategy_directory) return nullptr;
  const auto& proof=*a.receiver_restart;
  const auto before=end_.cut();
  if (!before || before->isolated || before->term || before->facts ||
      !proof.previous_term || !proof.owner || !proof.previous_reports_closed ||
      Anchor{proof.device,proof.inode}!=anchor_ || proof.deployment_id!=deployment_id_) return nullptr;
  return &end_.venue_;
}

std::optional<LeasedCounterV1::Channel> LeasedCounterV1::recover(
    const CounterAuthorityV1& a) noexcept {
  const auto restored=end_.cut();
  if (!restored || restored->orders!=a.order_count || !restored->orders) return {};
  const auto& proof=*a.receiver_restart;
  return grant(*restored,proof.previous_term,proof.owner,a.last_quote,a.quote_barrier,{});
}

bool LeasedCounterV1::bind_receiver(MemoryReceiverPermitV1 permit) noexcept {
  return local() && end_.venue_.bind_receiver(permit);
}

CounterDispatchV1 LeasedCounterV1::try_receive(const Channel& channel,Word term,Word now_ns,
    MemoryRouteFactV1& command,Word& reference) noexcept {
  command={};
  reference=0;
  if (!local()) return CounterDispatchV1::Fenced;
  return end_.receive(channel,term,now_ns,command,reference);
}

std::optional<LeasedCounterV1::Channel> LeasedCounterV1::grant(const Cut& verified,
    Word expected,Word owner,Word last_quote,Word barrier,std::function<int(int)> sync_hook,
    Word receiver_barrier_ns) noexcept {
  if (!owner || expected==UINT64_MAX || verified.isolated || expected<verified.term ||
      !barrier || barrier<verified.quote_barrier || barrier<observed_barrier_ ||
      last_quote<verified.last_quote || last_quote>directory_->range().max_quote ||
      end_.cut()!=verified) return {};
  // Keep this floor on the controller. Only activate() can publish it to
  // the venue while holding the same admission turn as dispatch.
  observed_receiver_ns_=std::max({observed_receiver_ns_,verified.receiver_ns,receiver_barrier_ns});
  // A fresh replacement starts its local log at zero but never resets
  // the externally visible term, including on subsequent restarts.
  if (expected<retired_host_term_ ||
      !lease_.acquire(path_,anchor_,binding_,expected-retired_host_term_,owner,last_quote,
                      std::move(sync_hook)))
    return {};
  // The local lease has consumed this term. Preserve its feed cutoff even
  // if the witness reply is lost. Only a confirmed term can be continued
  // by activate() without independent recovery evidence.
  observed_barrier_=barrier;
  if (witness_id_) {
    bool confirmed=false;
    try {
      confirmed=confirm_({witness_id_,anchor_.device,anchor_.inode,deployment_id_,
                          expected+1,owner,last_quote,barrier,observed_receiver_ns_});
    } catch (...) { confirmed=false; }
    if (!confirmed) {
      lease_.release();
      return {};
    }
  }
  // Reports can advance the cut during sync. Recheck it under the actual
  // admission turn. Failure consumes the term without publishing a channel.
  if (local()) {
    observed_term_=expected+1;
    if (auto next=end_.activate(verified,observed_term_,last_quote,barrier,observed_receiver_ns_)) return next;
  }
  lease_.release();
  return {};
}

bool LeasedCounterV1::revoke(const Channel& prior) noexcept {
  if (!control() || !end_.revoke(prior)) return false;
  lease_.release();
  return true;
}

CounterDispatchV1 LeasedCounterV1::try_command(const Channel& channel,Word term,
    const MemoryScopeV1& source,const MemoryRouteFactV1& command,Word original,
    Word& reference,const MemoryDispatchTimeV1& timing,Word now_ns) noexcept {
  runtime::HotPathIoScopeV1 hot;
  reference=0;
  if (!local() || !directory_) return CounterDispatchV1::Fenced;
  // Even a business rejection must reach the receiver turn. Only the
  // current sender for this scope can advance the trusted clock there.
  auto* slot=matching_reference(command,original,timing);
  const auto result=end_.dispatch(channel,term,source,command,timing,now_ns,slot,
                                  original,&directory_->range());
  if (result==CounterDispatchV1::Applied) reference=original;
  return result;
}

LeasedCounterV1::Word* LeasedCounterV1::matching_reference(
    const MemoryRouteFactV1& command,Word original,const MemoryDispatchTimeV1& timing) noexcept {
  if (!directory_->matches(command,original,parents_.get())) return nullptr;
  const auto& range=directory_->range();
  if (command.kind==MemoryRouteKindV1::Submit) {
    const auto& p=command.plan;
    // matches() bounded the sequence. Provisioning checked the entire
    // intent range for overflow, including the last authorized quote.
    if (p.intent_id!=strategy_.intent_id_base+command.quote_sequence ||
        p.side!=strategy_.side || p.limit_price_ticks!=strategy_.threshold_ticks ||
        p.lots!=strategy_.lots || timing.max_age_ns!=strategy_.max_age_ns)
      return nullptr;
  } else if (command.event_id>=range.first_event &&
             command.event_id-range.first_event<range.slots) {
    // The owner reserves the full submit interval before replay. Allow
    // retry with a valid cancel ID even when new orders are isolated.
    return nullptr;
  }
  return &references_[command.plan.order_id-range.first_order];
}

CounterDispatchV1 LeasedCounterV1::try_report(const MemoryScopeV1& source,
                                              const MemoryRouteFactV1& report) noexcept {
  if (!local() || !directory_) return CounterDispatchV1::Fenced;
  return end_.report(source,report,parents_.get(),directory_->range().first_order);
}
} // namespace gtrader::execution_projection

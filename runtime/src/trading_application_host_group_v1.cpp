#include <gtrader/runtime/trading_application_host_group_v1.hpp>

#include <algorithm>
#include <exception>
#include <limits>
#include <utility>

namespace gtrader::runtime {
namespace {
using Status=TradingApplicationStatusV1;
using State=TradingApplicationStateV1;

std::uint64_t allocate_group_id() noexcept {
  static std::atomic<std::uint64_t> next{1};
  auto id=next.load(std::memory_order_relaxed);
  while (id!=0) {
    const auto after=id==std::numeric_limits<std::uint64_t>::max() ? 0 : id+1;
    if (next.compare_exchange_weak(id,after,std::memory_order_relaxed)) return id;
  }
  return 0;
}

// Each arrival publishes its slot. The acquire/release chain publishes
// all slots to the controller when the final arrival is observed.
void arrive(std::atomic<std::size_t>& arrivals) noexcept {
  arrivals.fetch_add(1,std::memory_order_acq_rel);
  arrivals.notify_one();
}

void wait_for_owners(const std::atomic<std::size_t>& arrivals,
                     std::size_t expected) noexcept {
  auto observed=arrivals.load(std::memory_order_acquire);
  while (observed!=expected) {
    arrivals.wait(observed,std::memory_order_acquire);
    observed=arrivals.load(std::memory_order_acquire);
  }
}
}

TradingApplicationSubmissionGuardV1::TradingApplicationSubmissionGuardV1(
    TradingApplicationSubmissionGuardV1&& other) noexcept
    :admission_(std::exchange(other.admission_,nullptr)) {}

TradingApplicationSubmissionGuardV1::~TradingApplicationSubmissionGuardV1() noexcept {
  if (admission_) admission_->fetch_sub(1,std::memory_order_release);
}

TradingApplicationHostGroupV1::TradingApplicationHostGroupV1() noexcept
    :group_id_(allocate_group_id()) {}

TradingApplicationHostGroupV1::~TradingApplicationHostGroupV1() {
  if (controller_!=std::this_thread::get_id() ||
      std::any_of(owners_.begin(),owners_.begin()+size_,
          [](const auto& owner) { return owner.thread.joinable(); }))
    std::terminate();
}

Status TradingApplicationHostGroupV1::add_owner(std::size_t visit_budget,
    TradingApplicationOwnerCallbacksV1 callbacks) noexcept {
  if (controller_!=std::this_thread::get_id()) return Status::WrongThread;
  if (state_!=State::Configuring) return Status::WrongState;
  if (!visit_budget || !callbacks.configure || !callbacks.on_visits)
    return Status::InvalidConfig;
  if (size_==owners_.size()) return Status::Full;
  auto& owner=owners_[size_++];
  owner.callbacks=callbacks;
  owner.budget=visit_budget;
  return Status::Ok;
}

void TradingApplicationHostGroupV1::publish(Phase phase) noexcept {
  phase_.store(phase,std::memory_order_release);
  phase_.notify_all();
}

TradingApplicationHostGroupV1::Phase TradingApplicationHostGroupV1::wait_for_change(
    Phase phase) const noexcept {
  phase_.wait(phase,std::memory_order_acquire);
  return phase_.load(std::memory_order_acquire);
}

Status TradingApplicationHostGroupV1::configuration_status() const noexcept {
  std::array<PartitionKeyV1,kCapacity*TradingApplicationHostV1::kCapacity> keys{};
  auto end=keys.begin();
  for (std::size_t i=0;i<size_;++i) {
    const auto& owner=owners_[i];
    if (owner.configured!=Status::Ok) return owner.configured;
    end=std::copy_n(owner.keys.begin(),owner.key_count,end);
  }
  std::sort(keys.begin(),end,[](const auto& left,const auto& right) {
    if (left.tenant!=right.tenant) return left.tenant<right.tenant;
    return left.partition<right.partition;
  });
  return std::adjacent_find(keys.begin(),end)==end ? Status::Ok : Status::Duplicate;
}

Status TradingApplicationHostGroupV1::start() noexcept {
  if (controller_!=std::this_thread::get_id()) return Status::WrongThread;
  if (state_!=State::Configuring) return Status::WrongState;
  if (!size_) return Status::InvalidConfig;
  if (!group_id_) return Status::Full;

  try {
    for (std::size_t i=0;i<size_;++i)
      owners_[i].thread=std::thread([this,i] { owner_main(i,false); });
  } catch (...) {
    return fail_start(Status::StartFailed);
  }

  publish(Phase::Configure);
  wait_for_owners(configured_,size_);
  const auto configured=configuration_status();
  if (configured!=Status::Ok) return fail_start(configured);

  publish(Phase::Prepare);
  wait_for_owners(prepared_,size_);
  if (std::any_of(owners_.begin(),owners_.begin()+size_,
          [](const auto& owner) { return owner.prepared!=Status::Ok; }))
    return fail_start(Status::StartFailed);

  state_=State::Running;
  // The successful startup phase publishes the owner admission mask.
  for (std::size_t i=0;i<size_;++i)
    owners_[i].admission.store(kAdmissionOpen,std::memory_order_relaxed);
  accepting_owners_.store(owner_bit(size_)-1,std::memory_order_relaxed);
  publish(Phase::Run);
  return Status::Ok;
}

void TradingApplicationHostGroupV1::owner_main(std::size_t owner_index,bool restarting) noexcept {
  if (!restarting && wait_for_change(Phase::Launch)!=Phase::Configure) return;
  auto& owner=owners_[owner_index];
  if (restarting && owner.restart_phase.load(std::memory_order_acquire)==RestartPhase::CancelRequested) {
    finish_unreleased_restart(owner);
    return;
  }
  const auto result=run_owner(owner,restarting);
  if (owner.callbacks.release_configuration)
    owner.callbacks.release_configuration(owner.callbacks.context);
  if (result!=Status::Pending) owner.result.store(result,std::memory_order_release);
  else if (restarting) finish_unreleased_restart(owner);
}

void TradingApplicationHostGroupV1::finish_unreleased_restart(Owner& owner) noexcept {
  // Publish the terminal attempt only after configuration release. Stop
  // can claim an in-flight attempt but cannot replace a completed failure.
  auto preparing=RestartPhase::Preparing;
  if (!owner.restart_phase.compare_exchange_strong(preparing,RestartPhase::Failed,
          std::memory_order_release,std::memory_order_relaxed))
    owner.restart_phase.store(RestartPhase::Cancelled,std::memory_order_release);
  owner.restart_phase.notify_one();
}

Status TradingApplicationHostGroupV1::run_owner(Owner& owner,bool restarting) noexcept {
  TradingApplicationHostV1 host(owner.budget);
  host.startup_held_=true;
  owner.configured=owner.callbacks.configure(owner.callbacks.context,host);
  if (owner.configured==Status::Ok) owner.configured=host.startup_status();
  if (restarting) {
    if (owner.configured==Status::Ok) {
      const auto end=owner.keys.begin()+owner.key_count;
      if (host.size_!=owner.key_count ||
          std::any_of(host.partitions_.begin(),host.partitions_.begin()+host.size_,
              [&](const auto& partition) {
                return std::find(owner.keys.begin(),end,partition.loop->partition_key())==end;
              })) owner.configured=Status::InvalidPartition;
    }
    owner.prepared=owner.configured;
    if (owner.prepared!=Status::Ok ||
        owner.restart_phase.load(std::memory_order_acquire)==RestartPhase::CancelRequested)
      return Status::Pending;
    host.startup_held_=false;
    owner.prepared=host.start();
    if (owner.prepared!=Status::Ok) return Status::Pending;
    auto preparing=RestartPhase::Preparing;
    if (owner.restart_phase.compare_exchange_strong(preparing,RestartPhase::Prepared,
            std::memory_order_release,std::memory_order_relaxed)) {
      owner.restart_phase.notify_one();
      owner.restart_phase.wait(RestartPhase::Prepared,std::memory_order_acquire);
    }
    if (owner.restart_phase.load(std::memory_order_acquire)!=RestartPhase::Released) {
      host.abort_unreleased_start();
      return Status::Pending;
    }
  } else {
    if (owner.configured==Status::Ok) {
      owner.key_count=host.size_;
      for (std::size_t i=0;i<owner.key_count;++i)
        owner.keys[i]=host.partitions_[i].loop->partition_key();
    }
    arrive(configured_);
    if (wait_for_change(Phase::Configure)!=Phase::Prepare) return Status::Pending;

    host.startup_held_=false;
    owner.prepared=host.start();
    arrive(prepared_);
    if (wait_for_change(Phase::Prepare)==Phase::Abort) {
      if (owner.prepared==Status::Ok) host.abort_unreleased_start();
      return Status::Pending;
    }
  }

  std::array<PartitionVisitV1,TradingApplicationHostV1::kCapacity> visits{};
  bool stopping=false;
  bool fault_reported=false;
  constexpr auto active_admission=kAdmissionOpen|kInFlightMask;
  for (;;) {
    if (!stopping && !(owner.admission.load(std::memory_order_acquire)&active_admission)) {
      if (host.request_stop()!=Status::Ok) std::terminate();
      stopping=true;
    }
    if (stopping && host.state()==State::Drained) {
      const auto status=host.finish();
      if (status!=Status::Pending) return status;
      std::this_thread::yield();
      continue;
    }

    const auto result=host.run(visits);
    if (result.status!=Status::Ok) std::terminate();
    const auto samples=std::span<const PartitionVisitV1>(visits).first(result.visited);
    bool progressed=false;
    for (const auto& visit:samples) {
      progressed|=visit.tick.status==EventLoopTickStatusV1::Progress;
      if (!fault_reported && visit.tick.status==EventLoopTickStatusV1::Faulted) {
        owner.fault_observed.store(true,std::memory_order_release);
        fault_reported=true;
      }
    }
    host.busy_=true;
    {
      HotPathIoScopeV1 scope;
      owner.callbacks.on_visits(owner.callbacks.context,samples);
    }
    host.busy_=false;
    if (!progressed) std::this_thread::yield();
  }
}

void TradingApplicationHostGroupV1::join_owners() noexcept {
  for (std::size_t i=0;i<size_;++i) {
    auto& owner=owners_[i];
    if (owner.thread.joinable()) owner.thread.join();
    owner.restart_phase.store(RestartPhase::Idle,std::memory_order_relaxed);
  }
}

Status TradingApplicationHostGroupV1::fail_start(Status status) noexcept {
  publish(Phase::Abort);
  join_owners();
  state_=State::Failed;
  return status;
}

Status TradingApplicationHostGroupV1::request_owner_stop(std::size_t owner_index) noexcept {
  if (controller_!=std::this_thread::get_id()) return Status::WrongThread;
  if (owner_index>=size_) return Status::InvalidConfig;
  if (state_==State::Quiescing) return Status::Ok;
  if (state_!=State::Running) return Status::WrongState;
  owners_[owner_index].admission.fetch_and(~kAdmissionOpen,std::memory_order_release);
  accepting_owners_.fetch_and(~owner_bit(owner_index),std::memory_order_release);
  cancel_restart(owners_[owner_index]);
  return Status::Ok;
}

bool TradingApplicationHostGroupV1::restart_pending(RestartPhase phase) noexcept {
  return phase==RestartPhase::Preparing || phase==RestartPhase::Prepared ||
         phase==RestartPhase::CancelRequested;
}

void TradingApplicationHostGroupV1::cancel_restart(Owner& owner) noexcept {
  auto phase=owner.restart_phase.load(std::memory_order_relaxed);
  while (phase==RestartPhase::Preparing || phase==RestartPhase::Prepared) {
    if (owner.restart_phase.compare_exchange_strong(phase,RestartPhase::CancelRequested,
            std::memory_order_release,std::memory_order_relaxed)) {
      owner.restart_phase.notify_one();
      return;
    }
  }
}

Status TradingApplicationHostGroupV1::finish_owner(std::size_t owner_index) noexcept {
  if (controller_!=std::this_thread::get_id()) return Status::WrongThread;
  if (owner_index>=size_) return Status::InvalidConfig;
  auto& owner=owners_[owner_index];
  if (restart_pending(owner.restart_phase.load(std::memory_order_acquire))) return Status::Pending;
  const auto result=owner.result.load(std::memory_order_acquire);
  if (result==Status::Pending) {
    if ((state_!=State::Running && state_!=State::Quiescing) ||
        (owner.admission.load(std::memory_order_relaxed)&kAdmissionOpen))
      return Status::WrongState;
    return Status::Pending;
  }
  if (owner.thread.joinable()) owner.thread.join();
  owner.restart_phase.store(RestartPhase::Idle,std::memory_order_relaxed);
  return result;
}

Status TradingApplicationHostGroupV1::restart_owner(std::size_t owner_index,
    TradingApplicationOwnerCallbacksV1 callbacks) noexcept {
  const auto requested=request_owner_restart(owner_index,callbacks);
  if (requested!=Status::Ok) return requested;
  owners_[owner_index].restart_phase.wait(RestartPhase::Preparing,std::memory_order_acquire);
  return finish_owner_restart(owner_index);
}

Status TradingApplicationHostGroupV1::request_owner_restart(std::size_t owner_index,
    TradingApplicationOwnerCallbacksV1 callbacks) noexcept {
  if (controller_!=std::this_thread::get_id()) return Status::WrongThread;
  if (owner_index>=size_ || !callbacks.configure || !callbacks.on_visits)
    return Status::InvalidConfig;
  auto& owner=owners_[owner_index];
  const auto previous=owner.result.load(std::memory_order_relaxed);
  if (state_!=State::Running || owner.thread.joinable() || previous==Status::Pending)
    return Status::WrongState;
  const auto admission=owner.admission.load(std::memory_order_relaxed);
  constexpr auto advance=kAdmissionStep+kAdmissionOpen;
  if (admission>std::numeric_limits<std::uint64_t>::max()-advance) return Status::Full;

  owner.callbacks=callbacks;
  owner.restart_phase.store(RestartPhase::Preparing,std::memory_order_relaxed);
  try {
    owner.thread=std::thread([this,owner_index] { owner_main(owner_index,true); });
  } catch (...) {
    owner.restart_phase.store(RestartPhase::Idle,std::memory_order_relaxed);
    return Status::StartFailed;
  }
  return Status::Ok;
}

Status TradingApplicationHostGroupV1::finish_owner_restart(std::size_t owner_index) noexcept {
  if (controller_!=std::this_thread::get_id()) return Status::WrongThread;
  if (owner_index>=size_) return Status::InvalidConfig;
  if (state_!=State::Running && state_!=State::Quiescing) return Status::WrongState;
  auto& owner=owners_[owner_index];
  const auto phase=owner.restart_phase.load(std::memory_order_acquire);
  if (phase==RestartPhase::Failed || phase==RestartPhase::Cancelled) {
    owner.thread.join();
    owner.restart_phase.store(RestartPhase::Idle,std::memory_order_relaxed);
    if (phase==RestartPhase::Cancelled) return Status::Cancelled;
    return owner.prepared==Status::Pending ? Status::StartFailed : owner.prepared;
  }
  if (phase!=RestartPhase::Prepared || state_!=State::Running)
    return restart_pending(phase) ? Status::Pending : Status::WrongState;
  const auto previous=owner.result.load(std::memory_order_relaxed);
  if (previous==Status::PartitionFaulted) prior_owner_fault_=true;
  owner.result.store(Status::Pending,std::memory_order_relaxed);
  owner.admission.store(owner.admission.load(std::memory_order_relaxed)+kAdmissionStep+kAdmissionOpen,
      std::memory_order_release);
  accepting_owners_.fetch_or(owner_bit(owner_index),std::memory_order_release);
  owner.restart_phase.store(RestartPhase::Released,std::memory_order_release);
  owner.restart_phase.notify_one();
  return Status::Ok;
}

Status TradingApplicationHostGroupV1::request_stop() noexcept {
  if (controller_!=std::this_thread::get_id()) return Status::WrongThread;
  if (state_==State::Quiescing) return Status::Ok;
  if (state_!=State::Running) return Status::WrongState;
  state_=State::Quiescing;
  publish(Phase::Stop);
  for (std::size_t i=0;i<size_;++i) {
    owners_[i].admission.fetch_and(~kAdmissionOpen,std::memory_order_release);
    cancel_restart(owners_[i]);
  }
  accepting_owners_.store(0,std::memory_order_release);
  return Status::Ok;
}

Status TradingApplicationHostGroupV1::finish() noexcept {
  if (controller_!=std::this_thread::get_id()) return Status::WrongThread;
  if (state_!=State::Quiescing) return Status::WrongState;
  if (std::any_of(owners_.begin(),owners_.begin()+size_,[](const auto& owner) {
        return restart_pending(owner.restart_phase.load(std::memory_order_acquire)) ||
               owner.result.load(std::memory_order_acquire)==Status::Pending;
      })) return Status::Pending;
  join_owners();
  const bool faulted=prior_owner_fault_ || std::any_of(owners_.begin(),owners_.begin()+size_,
      [](const auto& owner) { return owner.result.load(std::memory_order_relaxed)!=Status::Ok; });
  state_=faulted ? State::Failed : State::Stopped;
  return faulted ? Status::PartitionFaulted : Status::Ok;
}

std::optional<State> TradingApplicationHostGroupV1::state() const noexcept {
  if (controller_!=std::this_thread::get_id()) return std::nullopt;
  return state_;
}

std::optional<bool> TradingApplicationHostGroupV1::owner_has_faulted_partition(
    std::size_t owner_index) const noexcept {
  if (controller_!=std::this_thread::get_id() || owner_index>=size_) return std::nullopt;
  const auto phase=phase_.load(std::memory_order_relaxed);
  if (phase!=Phase::Run && phase!=Phase::Stop) return std::nullopt;
  return owners_[owner_index].fault_observed.load(std::memory_order_acquire);
}

std::optional<Status> TradingApplicationHostGroupV1::owner_result(
    std::size_t owner_index) const noexcept {
  if (controller_!=std::this_thread::get_id() || owner_index>=size_) return std::nullopt;
  const auto& owner=owners_[owner_index];
  if (owner.thread.joinable()) return std::nullopt;
  const auto result=owner.result.load(std::memory_order_relaxed);
  return result==Status::Pending ? std::nullopt : std::optional{result};
}

bool TradingApplicationHostGroupV1::accepting_submissions() const noexcept {
  return phase_.load(std::memory_order_acquire)==Phase::Run &&
         accepting_owners_.load(std::memory_order_acquire)!=0;
}

bool TradingApplicationHostGroupV1::owner_accepting_submissions(
    std::size_t owner_index) const noexcept {
  return owner_accepting_submissions(TradingApplicationOwnerTicketV1{
      group_id_,owner_index,kAdmissionOpen});
}

std::optional<TradingApplicationOwnerTicketV1> TradingApplicationHostGroupV1::owner_submission_ticket(
    std::size_t owner_index) const noexcept {
  if (controller_!=std::this_thread::get_id() || owner_index>=size_ || state_!=State::Running)
    return std::nullopt;
  const auto admission=owners_[owner_index].admission.load(std::memory_order_relaxed);
  if (!(admission&kAdmissionOpen)) return std::nullopt;
  return TradingApplicationOwnerTicketV1{group_id_,owner_index,admission&~kInFlightMask};
}

bool TradingApplicationHostGroupV1::owner_accepting_submissions(
    TradingApplicationOwnerTicketV1 ticket) const noexcept {
  return ticket.group_id_==group_id_ && ticket.index_<kCapacity &&
         phase_.load(std::memory_order_acquire)==Phase::Run &&
         (owners_[ticket.index_].admission.load(std::memory_order_acquire)&~kInFlightMask)==
             ticket.admission_;
}

std::optional<TradingApplicationSubmissionGuardV1>
TradingApplicationHostGroupV1::try_begin_submission(
    TradingApplicationOwnerTicketV1 ticket) noexcept {
  if (ticket.group_id_!=group_id_ || ticket.index_>=kCapacity ||
      phase_.load(std::memory_order_acquire)!=Phase::Run) return std::nullopt;
  auto& admission=owners_[ticket.index_].admission;
  auto observed=admission.load(std::memory_order_relaxed);
  if ((observed&~kInFlightMask)!=ticket.admission_ ||
      (observed&kInFlightMask)==kInFlightMask ||
      !admission.compare_exchange_strong(observed,observed+1,
          std::memory_order_acq_rel,std::memory_order_relaxed)) return std::nullopt;
  TradingApplicationSubmissionGuardV1 guard(admission);
  // Group stop closes the shared phase before clearing individual open bits.
  if (phase_.load(std::memory_order_acquire)!=Phase::Run) return std::nullopt;
  return guard;
}

} // namespace gtrader::runtime

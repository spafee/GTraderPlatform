#include <gtrader/runtime/trading_application_host_group_v1.hpp>

#include <algorithm>
#include <exception>
#include <limits>
#include <thread>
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
  progress_sequence_.fetch_add(1,std::memory_order_release);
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
    const auto configured=owner.configured.load(std::memory_order_acquire);
    if (configured==Status::Pending) return Status::StartFailed;
    if (configured!=Status::Ok) return configured;
    if (owner.restart_phase.load(std::memory_order_acquire)==RestartPhase::CancelRequested)
      return Status::Pending;
    end=std::copy_n(owner.keys.begin(),owner.key_count,end);
  }
  std::sort(keys.begin(),end,[](const auto& left,const auto& right) {
    if (left.tenant!=right.tenant) return left.tenant<right.tenant;
    return left.partition<right.partition;
  });
  return std::adjacent_find(keys.begin(),end)==end ? Status::Ok : Status::Duplicate;
}

void TradingApplicationHostGroupV1::set_group_stage(
    TradingApplicationHostGroupStageV1 stage) noexcept {
  group_stage_=stage;
  progress_sequence_.fetch_add(1,std::memory_order_release);
}

void TradingApplicationHostGroupV1::set_owner_stage(Owner& owner,
    TradingApplicationOwnerStageV1 stage) noexcept {
  owner.stage.store(stage,std::memory_order_release);
  progress_sequence_.fetch_add(1,std::memory_order_release);
}

void TradingApplicationHostGroupV1::mark_owner_exited(Owner& owner) noexcept {
  const auto result=owner.result.load(std::memory_order_relaxed);
  set_owner_stage(owner,result==Status::Pending || result==Status::Ok
      ? TradingApplicationOwnerStageV1::Exited
      : TradingApplicationOwnerStageV1::Failed);
  owner.thread_exited.store(true,std::memory_order_release);
  progress_sequence_.fetch_add(1,std::memory_order_release);
}

Status TradingApplicationHostGroupV1::request_start() noexcept {
  if (controller_!=std::this_thread::get_id()) return Status::WrongThread;
  if (state_!=State::Configuring || start_phase_!=StartPhase::NotRequested)
    return Status::WrongState;
  if (!size_) return Status::InvalidConfig;
  if (!group_id_) return Status::Full;

  start_phase_=StartPhase::Launching;
  set_group_stage(TradingApplicationHostGroupStageV1::Launching);
  for (std::size_t i=0;i<size_;++i) {
    auto& owner=owners_[i];
    owner.thread_exited.store(false,std::memory_order_relaxed);
    set_owner_stage(owner,TradingApplicationOwnerStageV1::Configuring);
    try {
      owners_[i].thread=std::thread([this,i] { owner_main(i,false); });
      ++launched_;
    } catch (...) {
      owner.thread_exited.store(true,std::memory_order_relaxed);
      set_owner_stage(owner,TradingApplicationOwnerStageV1::NotLaunched);
      start_result_=Status::StartFailed;
      start_phase_=StartPhase::RollingBack;
      set_group_stage(TradingApplicationHostGroupStageV1::RollingBack);
      publish(Phase::Abort);
      if (!launched_) {
        start_phase_=StartPhase::Failed;
        state_=State::Failed;
        set_group_stage(TradingApplicationHostGroupStageV1::Failed);
        return Status::StartFailed;
      }
      return Status::Pending;
    }
  }
  start_phase_=StartPhase::ConfiguringOwners;
  set_group_stage(TradingApplicationHostGroupStageV1::ConfiguringOwners);
  publish(Phase::Configure);
  return Status::Ok;
}

Status TradingApplicationHostGroupV1::finish_start_progress() noexcept {
  if (start_phase_==StartPhase::Running) return Status::Ok;
  if (start_phase_==StartPhase::Failed) return start_result_;
  if (start_phase_==StartPhase::NotRequested || start_phase_==StartPhase::Launching)
    return Status::WrongState;

  if (start_phase_==StartPhase::ConfiguringOwners &&
      configured_.load(std::memory_order_acquire)==size_) {
    const auto configured=configuration_status();
    if (configured==Status::Pending) return Status::Pending;
    if (configured!=Status::Ok) {
      start_result_=configured;
      start_phase_=StartPhase::RollingBack;
      set_group_stage(TradingApplicationHostGroupStageV1::RollingBack);
      publish(Phase::Abort);
      return Status::Pending;
    }
    start_phase_=StartPhase::PreparingOwners;
    set_group_stage(TradingApplicationHostGroupStageV1::PreparingOwners);
    publish(Phase::Prepare);
    return Status::Pending;
  }

  if (start_phase_==StartPhase::PreparingOwners &&
      prepared_.load(std::memory_order_acquire)==size_) {
    const bool prepared=std::all_of(owners_.begin(),owners_.begin()+size_,
        [](const auto& owner) {
          return owner.prepared.load(std::memory_order_acquire)==Status::Ok;
        });
    if (!prepared) {
      start_result_=Status::StartFailed;
      start_phase_=StartPhase::RollingBack;
      set_group_stage(TradingApplicationHostGroupStageV1::RollingBack);
      publish(Phase::Abort);
      return Status::Pending;
    }

    state_=State::Running;
    start_phase_=StartPhase::Running;
    set_group_stage(TradingApplicationHostGroupStageV1::Running);
    // The successful startup phase publishes the owner admission mask.
    for (std::size_t i=0;i<size_;++i)
      owners_[i].admission.store(kAdmissionOpen,std::memory_order_relaxed);
    accepting_owners_.store(owner_bit(size_)-1,std::memory_order_relaxed);
    publish(Phase::Run);
    return Status::Ok;
  }

  if (start_phase_==StartPhase::RollingBack) {
    const bool exited=std::all_of(owners_.begin(),owners_.begin()+launched_,
        [](const auto& owner) { return owner.thread_exited.load(std::memory_order_acquire); });
    if (exited) {
      for (std::size_t i=0;i<launched_;++i)
        if (owners_[i].thread.joinable()) owners_[i].thread.join();
      state_=State::Failed;
      start_phase_=StartPhase::Failed;
      set_group_stage(TradingApplicationHostGroupStageV1::Failed);
      return start_result_;
    }
  }
  return Status::Pending;
}

Status TradingApplicationHostGroupV1::finish_start_until(
    std::chrono::steady_clock::time_point deadline) noexcept {
  if (controller_!=std::this_thread::get_id()) return Status::WrongThread;
  for (;;) {
    const auto status=finish_start_progress();
    if (status!=Status::Pending) return status;
    const auto now=std::chrono::steady_clock::now();
    if (now>=deadline) return Status::Pending;
    const auto remaining=deadline-now;
    const auto poll_interval=std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::microseconds(100));
    const auto sleep=std::min(remaining,poll_interval);
    std::this_thread::sleep_for(sleep);
  }
}

Status TradingApplicationHostGroupV1::start() noexcept {
  const auto requested=request_start();
  if (requested!=Status::Ok && requested!=Status::Pending) return requested;
  return finish_start_until(std::chrono::steady_clock::time_point::max());
}

void TradingApplicationHostGroupV1::owner_main(std::size_t owner_index,bool restarting) noexcept {
  auto& owner=owners_[owner_index];
  if (!restarting && wait_for_change(Phase::Launch)!=Phase::Configure) {
    mark_owner_exited(owner);
    return;
  }
  if (restarting && owner.restart_phase.load(std::memory_order_acquire)==RestartPhase::CancelRequested) {
    finish_unreleased_restart(owner);
    mark_owner_exited(owner);
    return;
  }
  auto result=run_owner(owner,restarting);
  set_owner_stage(owner,TradingApplicationOwnerStageV1::ReleasingConfiguration);
  if (owner.callbacks.release_configuration)
    owner.callbacks.release_configuration(owner.callbacks.context);
  if (!restarting && result==Status::Pending) {
    const auto configured=owner.configured.load(std::memory_order_acquire);
    const auto prepared=owner.prepared.load(std::memory_order_acquire);
    if (configured!=Status::Pending && configured!=Status::Ok) result=configured;
    else if (configured==Status::Pending &&
             owner.stage.load(std::memory_order_acquire)==
                 TradingApplicationOwnerStageV1::ReleasingConfiguration) {
      // Pending is the controller's progress sentinel, not a valid
      // configuration callback result. The callback has returned once this
      // owner reaches Configured, so make that malformed result terminal.
      owner.configured.store(Status::StartFailed,std::memory_order_release);
      result=Status::StartFailed;
    }
    else if (prepared!=Status::Pending && prepared!=Status::Ok) result=prepared;
  }
  if (result!=Status::Pending) owner.result.store(result,std::memory_order_release);
  else if (restarting) finish_unreleased_restart(owner);
  mark_owner_exited(owner);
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
  set_owner_stage(owner,TradingApplicationOwnerStageV1::Configuring);
  auto configured=owner.callbacks.configure(owner.callbacks.context,host);
  if (configured==Status::Ok) configured=host.startup_status();
  if (restarting) {
    if (configured==Status::Ok) {
      const auto end=owner.keys.begin()+owner.key_count;
      if (host.size_!=owner.key_count ||
          std::any_of(host.partitions_.begin(),host.partitions_.begin()+host.size_,
              [&](const auto& partition) {
                return std::find(owner.keys.begin(),end,partition.loop->partition_key())==end;
              })) configured=Status::InvalidPartition;
    }
    owner.configured.store(configured,std::memory_order_release);
    set_owner_stage(owner,TradingApplicationOwnerStageV1::Configured);
    owner.prepared.store(configured,std::memory_order_release);
    if (configured!=Status::Ok ||
        owner.restart_phase.load(std::memory_order_acquire)==RestartPhase::CancelRequested)
      return Status::Pending;
    host.startup_held_=false;
    set_owner_stage(owner,TradingApplicationOwnerStageV1::Preparing);
    const auto prepared=host.start();
    owner.prepared.store(prepared,std::memory_order_release);
    if (prepared!=Status::Ok) return Status::Pending;
    set_owner_stage(owner,TradingApplicationOwnerStageV1::Prepared);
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
    owner.configured.store(configured,std::memory_order_release);
    set_owner_stage(owner,TradingApplicationOwnerStageV1::Configured);
    if (configured==Status::Ok) {
      owner.key_count=host.size_;
      for (std::size_t i=0;i<owner.key_count;++i)
        owner.keys[i]=host.partitions_[i].loop->partition_key();
    }
    arrive(configured_);
    if (wait_for_change(Phase::Configure)!=Phase::Prepare) return Status::Pending;

    host.startup_held_=false;
    set_owner_stage(owner,TradingApplicationOwnerStageV1::Preparing);
    owner.prepared.store(host.start(),std::memory_order_release);
    arrive(prepared_);
    if (wait_for_change(Phase::Prepare)==Phase::Abort) {
      if (owner.prepared.load(std::memory_order_acquire)==Status::Ok)
        host.abort_unreleased_start();
      return Status::Pending;
    }
  }

  set_owner_stage(owner,TradingApplicationOwnerStageV1::Running);

  std::array<PartitionVisitV1,TradingApplicationHostV1::kCapacity> visits{};
  bool stopping=false;
  bool fault_reported=false;
  constexpr auto active_admission=kAdmissionOpen|kInFlightMask;
  for (;;) {
    if (!stopping && !(owner.admission.load(std::memory_order_acquire)&active_admission)) {
      if (host.request_stop()!=Status::Ok) std::terminate();
      stopping=true;
      set_owner_stage(owner,TradingApplicationOwnerStageV1::Draining);
    }
    if (stopping && host.state()==State::Drained) {
      const auto status=host.finish();
      if (status!=Status::Pending) return status;
      set_owner_stage(owner,TradingApplicationOwnerStageV1::ProducerQuiescencePending);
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
  if (!owner.thread_exited.load(std::memory_order_acquire)) return Status::Pending;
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

Status TradingApplicationHostGroupV1::restart_owner_until(std::size_t owner_index,
    TradingApplicationOwnerCallbacksV1 callbacks,
    std::chrono::steady_clock::time_point deadline) noexcept {
  const auto requested=request_owner_restart(owner_index,callbacks);
  if (requested!=Status::Ok) return requested;
  for (;;) {
    const auto status=finish_owner_restart(owner_index);
    if (status!=Status::Pending) return status;
    const auto now=std::chrono::steady_clock::now();
    if (now>=deadline) return Status::Pending;
    std::this_thread::sleep_for(std::min(deadline-now,
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::microseconds(100))));
  }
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
  owner.configured.store(Status::Pending,std::memory_order_relaxed);
  owner.prepared.store(Status::Pending,std::memory_order_relaxed);
  owner.thread_exited.store(false,std::memory_order_relaxed);
  set_owner_stage(owner,TradingApplicationOwnerStageV1::Configuring);
  owner.restart_phase.store(RestartPhase::Preparing,std::memory_order_relaxed);
  try {
    owner.thread=std::thread([this,owner_index] { owner_main(owner_index,true); });
  } catch (...) {
    owner.thread_exited.store(true,std::memory_order_relaxed);
    set_owner_stage(owner,TradingApplicationOwnerStageV1::Exited);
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
    const auto prepared=owner.prepared.load(std::memory_order_acquire);
    return prepared==Status::Pending ? Status::StartFailed : prepared;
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
  set_group_stage(TradingApplicationHostGroupStageV1::Quiescing);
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
               owner.result.load(std::memory_order_acquire)==Status::Pending ||
               !owner.thread_exited.load(std::memory_order_acquire);
      })) return Status::Pending;
  join_owners();
  const bool faulted=prior_owner_fault_ || std::any_of(owners_.begin(),owners_.begin()+size_,
      [](const auto& owner) { return owner.result.load(std::memory_order_relaxed)!=Status::Ok; });
  state_=faulted ? State::Failed : State::Stopped;
  set_group_stage(faulted ? TradingApplicationHostGroupStageV1::Failed
                          : TradingApplicationHostGroupStageV1::Stopped);
  return faulted ? Status::PartitionFaulted : Status::Ok;
}

std::optional<State> TradingApplicationHostGroupV1::state() const noexcept {
  if (controller_!=std::this_thread::get_id()) return std::nullopt;
  return state_;
}

std::optional<TradingApplicationHostGroupSnapshotV1>
TradingApplicationHostGroupV1::snapshot() const noexcept {
  if (controller_!=std::this_thread::get_id()) return std::nullopt;
  TradingApplicationHostGroupSnapshotV1 result;
  result.stage=group_stage_;
  result.owner_count=size_;
  result.progress_sequence=progress_sequence_.load(std::memory_order_acquire);
  for (std::size_t i=0;i<size_;++i) {
    const auto& owner=owners_[i];
    auto& snapshot=result.owners[i];
    snapshot.stage=owner.stage.load(std::memory_order_acquire);
    snapshot.restart_phase=static_cast<TradingApplicationOwnerRestartStageV1>(
        owner.restart_phase.load(std::memory_order_acquire));
    snapshot.configured=owner.configured.load(std::memory_order_acquire);
    snapshot.prepared=owner.prepared.load(std::memory_order_acquire);
    snapshot.result=owner.result.load(std::memory_order_acquire);
    const auto admission=owner.admission.load(std::memory_order_acquire);
    snapshot.submission_guards=static_cast<std::uint16_t>(admission&kInFlightMask);
    snapshot.thread_exited=owner.thread_exited.load(std::memory_order_acquire);
  }
  return result;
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

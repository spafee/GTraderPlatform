#include <gtrader/runtime/trading_application_host_group_v1.hpp>

#include <algorithm>
#include <exception>

namespace gtrader::runtime {
namespace {
using Status=TradingApplicationStatusV1;
using State=TradingApplicationStateV1;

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

  try {
    for (std::size_t i=0;i<size_;++i)
      owners_[i].thread=std::thread([this,i] { owner_main(i); });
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
  accepting_owners_.store(owner_bit(size_)-1,std::memory_order_relaxed);
  publish(Phase::Run);
  return Status::Ok;
}

void TradingApplicationHostGroupV1::owner_main(std::size_t owner_index) noexcept {
  if (wait_for_change(Phase::Launch)!=Phase::Configure) return;
  auto& owner=owners_[owner_index];
  const auto result=run_owner(owner,owner_bit(owner_index));
  if (owner.callbacks.release_configuration)
    owner.callbacks.release_configuration(owner.callbacks.context);
  owner.result.store(result,std::memory_order_release);
}

Status TradingApplicationHostGroupV1::run_owner(
    Owner& owner,OwnerMask admission) noexcept {
  TradingApplicationHostV1 host(owner.budget);
  host.startup_held_=true;
  owner.configured=owner.callbacks.configure(owner.callbacks.context,host);
  if (owner.configured==Status::Ok) {
    owner.configured=host.startup_status();
    if (owner.configured==Status::Ok) {
      owner.key_count=host.size_;
      for (std::size_t i=0;i<owner.key_count;++i)
        owner.keys[i]=host.partitions_[i].loop->partition_key();
    }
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

  std::array<PartitionVisitV1,TradingApplicationHostV1::kCapacity> visits{};
  bool stopping=false;
  bool fault_reported=false;
  for (;;) {
    if (!stopping && !(accepting_owners_.load(std::memory_order_acquire)&admission)) {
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
  for (std::size_t i=0;i<size_;++i)
    if (owners_[i].thread.joinable()) owners_[i].thread.join();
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
  accepting_owners_.fetch_and(~owner_bit(owner_index),std::memory_order_release);
  return Status::Ok;
}

Status TradingApplicationHostGroupV1::finish_owner(std::size_t owner_index) noexcept {
  if (controller_!=std::this_thread::get_id()) return Status::WrongThread;
  if (owner_index>=size_) return Status::InvalidConfig;
  auto& owner=owners_[owner_index];
  const auto result=owner.result.load(std::memory_order_acquire);
  if (result==Status::Pending) {
    if ((state_!=State::Running && state_!=State::Quiescing) ||
        owner_accepting_submissions(owner_index)) return Status::WrongState;
    return Status::Pending;
  }
  if (owner.thread.joinable()) owner.thread.join();
  return result;
}

Status TradingApplicationHostGroupV1::request_stop() noexcept {
  if (controller_!=std::this_thread::get_id()) return Status::WrongThread;
  if (state_==State::Quiescing) return Status::Ok;
  if (state_!=State::Running) return Status::WrongState;
  state_=State::Quiescing;
  accepting_owners_.store(0,std::memory_order_release);
  publish(Phase::Stop);
  return Status::Ok;
}

Status TradingApplicationHostGroupV1::finish() noexcept {
  if (controller_!=std::this_thread::get_id()) return Status::WrongThread;
  if (state_!=State::Quiescing) return Status::WrongState;
  if (std::any_of(owners_.begin(),owners_.begin()+size_,[](const auto& owner) {
        return owner.result.load(std::memory_order_acquire)==Status::Pending;
      })) return Status::Pending;
  join_owners();
  const bool faulted=std::any_of(owners_.begin(),owners_.begin()+size_,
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
  return owner_index<kCapacity && phase_.load(std::memory_order_acquire)==Phase::Run &&
         (accepting_owners_.load(std::memory_order_acquire)&owner_bit(owner_index))!=0;
}

} // namespace gtrader::runtime

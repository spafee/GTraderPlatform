#include <gtrader/runtime/trading_application_host_v1.hpp>

#include <algorithm>
#include <exception>

namespace gtrader::runtime {
namespace {
using Status=TradingApplicationStatusV1;
using State=TradingApplicationStateV1;
using Exit=TradingApplicationExitV1;
}

TradingApplicationHostV1::~TradingApplicationHostV1() {
  if (owner_!=std::this_thread::get_id() || busy_ || scheduler_) std::terminate();
}

Status TradingApplicationHostV1::operation_status() const noexcept {
  if (owner_!=std::this_thread::get_id()) return Status::WrongThread;
  return busy_ ? Status::Busy : Status::Ok;
}

std::optional<State> TradingApplicationHostV1::state() const noexcept {
  if (owner_!=std::this_thread::get_id()) return std::nullopt;
  return state_;
}

Status TradingApplicationHostV1::add(InMemoryPartitionEventLoopV1& loop,
    TradingApplicationLifecycleV1 lifecycle) noexcept {
  const auto status=operation_status();
  if (status!=Status::Ok) return status;
  if (state_!=State::Configuring) return Status::WrongState;
  if (visit_budget_==0) return Status::InvalidConfig;
  if (!lifecycle.prepare || !lifecycle.producer_quiesced || !lifecycle.cleanup ||
      !loop.host_registration_ready(false)) return Status::InvalidPartition;
  const auto key=loop.partition_key();
  if (std::any_of(partitions_.begin(),partitions_.begin()+size_,
      [key](const auto& partition) { return partition.loop->partition_key()==key; }))
    return Status::Duplicate;
  if (size_==partitions_.size()) return Status::Full;
  partitions_[size_++]={&loop,lifecycle};
  return Status::Ok;
}

Status TradingApplicationHostV1::startup_status() const noexcept {
  if (state_!=State::Configuring) return Status::WrongState;
  if (visit_budget_==0 || size_==0) return Status::InvalidConfig;
  const auto ready=std::all_of(partitions_.begin(),partitions_.begin()+size_,
      [](const auto& partition) { return partition.loop->host_registration_ready(false); });
  return ready ? Status::Ok : Status::InvalidPartition;
}

Status TradingApplicationHostV1::start() noexcept {
  const auto status=operation_status();
  if (status!=Status::Ok) return status;
  if (startup_held_) return Status::Busy;
  const auto startup=startup_status();
  if (startup!=Status::Ok) return startup;

  busy_=true;
  scheduler_.emplace(visit_budget_);
  for (std::size_t i=0;i<size_;++i) {
    const auto& [loop,lifecycle]=partitions_[i];
    if (!lifecycle.prepare(lifecycle.context) || !loop->host_registration_ready(true) ||
        scheduler_->register_loop(*loop)!=PartitionSchedulerStatusV1::Ready) {
      rollback(i+1);
      busy_=false;
      return Status::StartFailed;
    }
  }
  state_=State::Running;
  busy_=false;
  return Status::Ok;
}

void TradingApplicationHostV1::abort_unreleased_start() noexcept {
  busy_=true;
  rollback(size_);
  busy_=false;
}

void TradingApplicationHostV1::rollback(std::size_t attempted) noexcept {
  for (std::size_t i=0;i<attempted;++i) partitions_[i].loop->abandon_host_start();
  scheduler_.reset();
  while (attempted) {
    const auto& lifecycle=partitions_[--attempted].lifecycle;
    lifecycle.cleanup(lifecycle.context,Exit::StartupRollback);
  }
  state_=State::Failed;
}

TradingApplicationPollV1 TradingApplicationHostV1::run(
    std::span<PartitionVisitV1> samples) noexcept {
  const auto status=operation_status();
  if (status!=Status::Ok) return {status};
  if (state_!=State::Running && state_!=State::Quiescing) return {Status::WrongState};
  if (samples.empty()) return {Status::InvalidConfig};
  busy_=true;
  const auto result=scheduler_->run(samples);
  if (state_==State::Quiescing && all_terminal()) state_=State::Drained;
  busy_=false;
  return {Status::Ok,result.visited};
}

bool TradingApplicationHostV1::all_terminal() const noexcept {
  return std::all_of(partitions_.begin(),partitions_.begin()+size_,
      [](const auto& partition) {
        const auto state=partition.loop->state();
        return state==EventLoopStateV1::Stopped || state==EventLoopStateV1::Faulted;
      });
}

Status TradingApplicationHostV1::request_stop() noexcept {
  const auto status=operation_status();
  if (status!=Status::Ok) return status;
  if (state_==State::Quiescing || state_==State::Drained) return Status::Ok;
  if (state_!=State::Running) return Status::WrongState;
  for (std::size_t i=0;i<size_;++i) {
    const auto& loop=*partitions_[i].loop;
    if (loop.state()==EventLoopStateV1::Faulted) continue;
    if (scheduler_->request_stop(loop.partition_key())!=PartitionSchedulerStatusV1::Ready)
      return Status::InvalidPartition;
  }
  state_=all_terminal() ? State::Drained : State::Quiescing;
  return Status::Ok;
}

Status TradingApplicationHostV1::finish() noexcept {
  const auto status=operation_status();
  if (status!=Status::Ok) return status;
  if (state_==State::Quiescing) return Status::Pending;
  if (state_!=State::Drained) return Status::WrongState;

  busy_=true;
  const bool producer_quiescence=
      std::all_of(partitions_.begin(),partitions_.begin()+size_,
          [](const auto& partition) {
            const auto& lifecycle=partition.lifecycle;
            return lifecycle.producer_quiesced(lifecycle.context);
          });
  if (!producer_quiescence) {
    busy_=false;
    return Status::Pending;
  }
  scheduler_.reset();
  bool faulted=false;
  for (std::size_t i=size_;i>0;--i) {
    const auto& [loop,lifecycle]=partitions_[i-1];
    const bool partition_faulted=loop->state()==EventLoopStateV1::Faulted;
    faulted|=partition_faulted;
    lifecycle.cleanup(lifecycle.context,partition_faulted ? Exit::Faulted : Exit::Drained);
  }
  state_=faulted ? State::Failed : State::Stopped;
  busy_=false;
  return faulted ? Status::PartitionFaulted : Status::Ok;
}

} // namespace gtrader::runtime

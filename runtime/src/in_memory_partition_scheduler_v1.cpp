#include <gtrader/runtime/in_memory_partition_scheduler_v1.hpp>

#include <algorithm>
#include <exception>

namespace gtrader::runtime {
namespace {
using Status=PartitionSchedulerStatusV1;
}

InMemoryPartitionSchedulerV1::~InMemoryPartitionSchedulerV1() {
  if (owner_!=std::this_thread::get_id() || running_) std::terminate();
  for (std::size_t i=0;i<size_;++i) loops_[i]->scheduled_=false;
}

Status InMemoryPartitionSchedulerV1::operation_status() const noexcept {
  if (owner_!=std::this_thread::get_id()) return Status::WrongThread;
  if (visit_budget_==0) return Status::InvalidConfig;
  return running_ ? Status::Busy : Status::Ready;
}

Status InMemoryPartitionSchedulerV1::register_loop(
    InMemoryPartitionEventLoopV1& loop) noexcept {
  const auto status=operation_status();
  if (status!=Status::Ready) return status;
  if (sealed_) return Status::Sealed;
  if (loop.owner_!=owner_ || loop.ticking_ || !loop.healthy())
    return Status::InvalidLoop;
  if (loop.scheduled_) return Status::AlreadyAttached;
  const auto key=loop.partition_key();
  const auto end=loops_.begin()+size_;
  if (std::any_of(loops_.begin(),end,[key](const auto* registered) {
        return registered->partition_key()==key;
      }))
    return Status::Duplicate;
  if (size_==loops_.size()) return Status::Full;
  loops_[size_++]=&loop;
  loop.scheduled_=true;
  return Status::Ready;
}

PartitionSchedulerRunV1 InMemoryPartitionSchedulerV1::run(
    std::span<PartitionVisitV1> samples) noexcept {
  const auto status=operation_status();
  if (status!=Status::Ready) return {status,0};
  const auto visits=std::min({visit_budget_,samples.size(),size_});
  if (visits==0) return {Status::Ready,0};
  sealed_=true;
  running_=true;
  for (std::size_t i=0;i<visits;++i) {
    auto& loop=*loops_[next_];
    next_=(next_+1)%size_;
    samples[i]={loop.partition_key(),loop.tick_owned()};
  }
  running_=false;
  return {Status::Ready,visits};
}

Status InMemoryPartitionSchedulerV1::request_stop(PartitionKeyV1 key) noexcept {
  const auto status=operation_status();
  if (status!=Status::Ready) return status;
  const auto end=loops_.begin()+size_;
  const auto found=std::find_if(loops_.begin(),end,[key](const auto* loop) {
    return loop->partition_key()==key;
  });
  if (found==end) return Status::UnknownPartition;
  return (*found)->request_stop_owned() ? Status::Ready : Status::StopRefused;
}

} // namespace gtrader::runtime

#include <gtrader/runtime/in_memory_partition_event_loop_v1.hpp>

#include <algorithm>

namespace gtrader::runtime {

InMemoryPartitionEventLoopV1::InMemoryPartitionEventLoopV1(
    InMemoryPartitionExecutorV1& executor,PartitionTransitionV2 command,
    std::span<const CompletionPortV1> ports) noexcept
    :executor_(executor),command_(command),port_count_(ports.size()),
     valid_(executor.healthy() && command.prepare && command.commit &&
            !ports.empty() && ports.size()<=kMaxPorts) {
  if (!valid_) return;
  for (std::size_t i=0;i<port_count_;++i) {
    if (!ports[i].poll) { valid_=false; return; }
    ports_[i]=ports[i];
  }
}

bool InMemoryPartitionEventLoopV1::bind_owner() noexcept {
  if (!healthy() || state_!=EventLoopStateV1::NotStarted ||
      !executor_.bind_owner()) return false;
  owner_=std::this_thread::get_id();
  state_=EventLoopStateV1::Running;
  return true;
}

EventLoopStateV1 InMemoryPartitionEventLoopV1::state() const noexcept {
  return valid_ && executor_.faulted() ? EventLoopStateV1::Faulted : state_;
}

bool InMemoryPartitionEventLoopV1::request_stop() noexcept {
  if (owner_!=std::this_thread::get_id() || scheduled_) return false;
  return request_stop_owned();
}

bool InMemoryPartitionEventLoopV1::request_stop_owned() noexcept {
  if (state()==EventLoopStateV1::Faulted) return false;
  if (state_!=EventLoopStateV1::Running) return true;
  const auto end=ports_.begin()+port_count_;
  if (!std::all_of(ports_.begin(),end,
                   [](const auto& port) { return port.drained!=nullptr; }))
    return false;
  executor_.submission_.close();
  state_=EventLoopStateV1::Quiescing;
  return true;
}

bool InMemoryPartitionEventLoopV1::healthy() const noexcept {
  return valid_ && executor_.healthy() && state_!=EventLoopStateV1::Stopped;
}

bool InMemoryPartitionEventLoopV1::host_registration_ready(
    bool prepared) const noexcept {
  if (!healthy() || scheduled_ || ticking_ || executor_.producer_bound_)
    return false;
  const bool owner_ready=prepared
      ? owner_==std::this_thread::get_id() && state_==EventLoopStateV1::Running
      : state_==EventLoopStateV1::NotStarted && !executor_.owner_bound_;
  return owner_ready &&
      std::all_of(ports_.begin(),ports_.begin()+port_count_,
                   [](const auto& port) { return port.drained!=nullptr; });
}

void InMemoryPartitionEventLoopV1::abandon_host_start() noexcept {
  executor_.latch_fault();
}

bool InMemoryPartitionEventLoopV1::ports_drained() const noexcept {
  HotPathIoScopeV1 scope;
  return std::all_of(ports_.begin(),ports_.begin()+port_count_,
                     [](const auto& port) { return port.drained(port.context); });
}

EventLoopTickResultV1 InMemoryPartitionEventLoopV1::tick() noexcept {
  if (!valid_) return {EventLoopTickStatusV1::InvalidConfig,
                       PartitionDrainStatusV1::Empty,0};
  if (owner_!=std::this_thread::get_id())
    return {EventLoopTickStatusV1::WrongThread,
            PartitionDrainStatusV1::Empty,0};
  if (scheduled_) return {EventLoopTickStatusV1::Scheduled};
  return tick_owned();
}

EventLoopTickResultV1 InMemoryPartitionEventLoopV1::tick_owned() noexcept {
  if (ticking_) return {EventLoopTickStatusV1::Busy};
  ticking_=true;
  const auto result=tick_impl();
  ticking_=false;
  return result;
}

EventLoopTickResultV1 InMemoryPartitionEventLoopV1::tick_impl() noexcept {
  if (state_==EventLoopStateV1::Stopped)
    return {EventLoopTickStatusV1::Stopped,PartitionDrainStatusV1::Empty,0};
  if (!healthy()) return {EventLoopTickStatusV1::Faulted,
                          PartitionDrainStatusV1::Empty,0};
  // Observe the producer's publication before sampling the command queue.
  if (state_==EventLoopStateV1::Quiescing &&
      executor_.submission_.close_complete())
    state_=EventLoopStateV1::Draining;
  bool all_empty=true;
  std::size_t consumed{};
  const auto first=next_first_;
  next_first_=(next_first_+1)%port_count_;
  for (std::size_t offset=0;offset<port_count_;++offset) {
    const auto& port=ports_[(first+offset)%port_count_];
    CompletionPollStatusV1 result;
    {
      HotPathIoScopeV1 scope;
      result=port.poll(port.context);
    }
    if (result==CompletionPollStatusV1::Fatal) {
      executor_.latch_fault();
      return {EventLoopTickStatusV1::Faulted,
              PartitionDrainStatusV1::Empty,consumed};
    }
    all_empty &= result==CompletionPollStatusV1::Empty;
    if (result==CompletionPollStatusV1::Consumed) ++consumed;
  }
  const auto command=executor_.drain_one_v2(command_);
  if (command==PartitionDrainStatusV1::Faulted ||
      command==PartitionDrainStatusV1::PrepareFailed ||
      command==PartitionDrainStatusV1::WrongThread ||
      command==PartitionDrainStatusV1::InvalidCallback) {
    executor_.latch_fault();
    return {EventLoopTickStatusV1::Faulted,command,consumed};
  }
  if (state_==EventLoopStateV1::Draining && all_empty &&
      command==PartitionDrainStatusV1::Empty && ports_drained()) {
    state_=EventLoopStateV1::Stopped;
    return {EventLoopTickStatusV1::Stopped,command,0};
  }
  if (consumed || command==PartitionDrainStatusV1::Drained)
    return {EventLoopTickStatusV1::Progress,command,consumed};
  if (command==PartitionDrainStatusV1::Backpressure)
    return {EventLoopTickStatusV1::Backpressure,command,0};
  return {EventLoopTickStatusV1::Idle,command,0};
}

} // namespace gtrader::runtime

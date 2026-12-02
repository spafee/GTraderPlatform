#include <gtrader/runtime/in_memory_partition_event_loop_v1.hpp>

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
  if (!valid_ || bound_ || !executor_.bind_owner()) return false;
  owner_=std::this_thread::get_id();
  bound_=true;
  return true;
}

bool InMemoryPartitionEventLoopV1::healthy() const noexcept {
  return valid_ && !faulted_ && executor_.healthy();
}

EventLoopTickResultV1 InMemoryPartitionEventLoopV1::tick() noexcept {
  if (!valid_) return {EventLoopTickStatusV1::InvalidConfig,
                       PartitionDrainStatusV1::Empty,0};
  if (!bound_ || owner_!=std::this_thread::get_id())
    return {EventLoopTickStatusV1::WrongThread,
            PartitionDrainStatusV1::Empty,0};
  if (!healthy()) return {EventLoopTickStatusV1::Faulted,
                          PartitionDrainStatusV1::Empty,0};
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
      faulted_=true;
      return {EventLoopTickStatusV1::Faulted,
              PartitionDrainStatusV1::Empty,consumed};
    }
    if (result==CompletionPollStatusV1::Consumed) ++consumed;
  }
  const auto command=executor_.drain_one_v2(command_);
  if (command==PartitionDrainStatusV1::Faulted ||
      command==PartitionDrainStatusV1::PrepareFailed ||
      command==PartitionDrainStatusV1::WrongThread ||
      command==PartitionDrainStatusV1::InvalidCallback) {
    faulted_=true;
    return {EventLoopTickStatusV1::Faulted,command,consumed};
  }
  if (consumed || command==PartitionDrainStatusV1::Drained)
    return {EventLoopTickStatusV1::Progress,command,consumed};
  if (command==PartitionDrainStatusV1::Backpressure)
    return {EventLoopTickStatusV1::Backpressure,command,0};
  return {EventLoopTickStatusV1::Idle,command,0};
}

} // namespace gtrader::runtime

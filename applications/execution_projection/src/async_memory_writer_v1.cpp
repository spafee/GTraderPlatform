#include <gtrader/execution_projection/async_memory_writer_v1.hpp>
#include <gtrader/execution_projection/in_memory_execution_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <chrono>
#include <utility>

namespace gtrader::execution_projection {

AsyncMemoryWriterV1::AsyncMemoryWriterV1(InMemoryExecutionV1& owner,
    std::filesystem::path path,MemorySidecarOpenModeV1 mode,runtime::JournalCommitIoV1 io) {
  const auto scope=owner.protected_scope();
  if (!scope || !owner.on_owner_thread() || !owner.session_->running ||
      runtime::HotPathIoScopeV1::active()) {
    state_.store(State::Failed);
    return;
  }
  worker_=std::thread([this,&owner,path=std::move(path),scope=*scope,mode,io] {
    try {
      MemorySidecarV1 file(path,scope,mode,io);
      while (file.healthy()) {
        // Acquire before observing an empty queue so a concurrent close
        // cannot hide the last publication behind an earlier empty poll.
        const bool closing=closing_.load(std::memory_order_acquire);
        const auto step=file.consume_batch(owner,MemorySidecarV1::max_batch);
        if (step==MemorySidecarStepV1::Failed || step==MemorySidecarStepV1::Unavailable)
          break;
        state_.store(State::Running,std::memory_order_release);
        if (step==MemorySidecarStepV1::Stored) continue;
        if (closing) {
          const auto rows=file.facts();
          if (file.healthy() && !owner.pending() && rows.size()==owner.delivered()) {
            state_.store(State::Drained,std::memory_order_release);
            return;
          }
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    } catch (...) {
      // Never unwind a storage failure through the trading thread.
    }
    state_.store(State::Failed,std::memory_order_release);
  });
}

bool AsyncMemoryWriterV1::finish() noexcept {
  if (runtime::HotPathIoScopeV1::active()) return false;
  closing_.store(true,std::memory_order_release);
  if (worker_.joinable()) worker_.join();
  return state()==State::Drained;
}

AsyncMemoryWriterV1::~AsyncMemoryWriterV1() {
  closing_.store(true,std::memory_order_release);
  if (worker_.joinable()) worker_.join();
}
} // namespace gtrader::execution_projection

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
    worker_.fail();
    return;
  }
  worker_.start([&owner,path=std::move(path),scope=*scope,mode,io](auto& worker) {
    MemorySidecarV1 file(path,scope,mode,io);
    std::uint64_t confirmed=0;
    while (file.healthy()) {
      // Observe close before polling, so it cannot hide the final publication.
      const bool closing=worker.closing();
      const auto step=file.consume_batch(owner,MemorySidecarV1::max_batch);
      if (step==MemorySidecarStepV1::Failed || step==MemorySidecarStepV1::Unavailable)
        return false;
      const auto delivered=owner.delivered();
      if (!worker.confirm(confirmed,delivered)) return false;
      confirmed=delivered;
      if (step==MemorySidecarStepV1::Stored) continue;
      if (closing) {
        const auto rows=file.facts();
        return file.healthy() && !owner.pending() && rows.size()==confirmed;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  });
}

bool AsyncMemoryWriterV1::finish() noexcept {
  if (runtime::HotPathIoScopeV1::active()) return false;
  worker_.join();
  return state()==State::Drained;
}

AsyncMemoryWriterV1::~AsyncMemoryWriterV1()=default;
} // namespace gtrader::execution_projection

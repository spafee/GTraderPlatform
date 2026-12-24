#pragma once

#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <atomic>

namespace gtrader::execution_projection {

// One consumer per protected session. Start after cold reconciliation, before
// publication. Neither the owner nor the Gateway polls this object for credit.
// The session and optional I/O hook context must outlive this worker.
class AsyncMemoryWriterV1 final {
public:
  enum class State { Starting, Running, Failed, Drained };
  AsyncMemoryWriterV1(InMemoryExecutionV1& owner,std::filesystem::path path,
      MemorySidecarOpenModeV1 mode,runtime::JournalCommitIoV1 io={});
  ~AsyncMemoryWriterV1();
  AsyncMemoryWriterV1(const AsyncMemoryWriterV1&)=delete;
  AsyncMemoryWriterV1& operator=(const AsyncMemoryWriterV1&)=delete;
  [[nodiscard]] State state() const noexcept { return state_.load(std::memory_order_acquire); }
  // Cold shutdown only, after all producers have stopped. Checks the entire
  // local cut. It cannot establish venue finality or authorize a new session.
  [[nodiscard]] bool finish() noexcept;
private:
  std::atomic<State> state_{State::Starting};
  std::atomic<bool> closing_{false};
  std::thread worker_;
};
} // namespace gtrader::execution_projection

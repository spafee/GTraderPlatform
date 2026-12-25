#pragma once

#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/runtime/async_archive_worker_v1.hpp>

namespace gtrader::execution_projection {

// One consumer per protected session. Start after cold reconciliation, before
// publication. Neither the owner nor the Gateway polls this object for credit.
// The session and optional I/O hook context must outlive this worker.
class AsyncMemoryWriterV1 final {
public:
  using State=runtime::AsyncArchiveWorkerV1::State;
  AsyncMemoryWriterV1(InMemoryExecutionV1& owner,std::filesystem::path path,
      MemorySidecarOpenModeV1 mode,runtime::JournalCommitIoV1 io={});
  ~AsyncMemoryWriterV1();
  AsyncMemoryWriterV1(const AsyncMemoryWriterV1&)=delete;
  AsyncMemoryWriterV1& operator=(const AsyncMemoryWriterV1&)=delete;
  [[nodiscard]] State state() const noexcept { return worker_.state(); }
  [[nodiscard]] auto progress() const noexcept { return worker_.progress(); }
  // Cold shutdown only, after all producers have stopped. Checks the entire
  // local cut. It cannot establish venue finality or authorize a new session.
  [[nodiscard]] bool finish() noexcept;
private:
  runtime::AsyncArchiveWorkerV1 worker_;
};
} // namespace gtrader::execution_projection

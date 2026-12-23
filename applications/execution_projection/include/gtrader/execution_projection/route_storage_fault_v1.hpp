#pragma once

#include <atomic>
#include <mutex>

namespace gtrader::execution_projection {

// A storage provider reports any fault in the protected range, including
// unread blocks and loss of notification coverage. One-way veto only.
// Preserve the same instance across rotation and owner replacement until
// independent recovery. An unset signal never authorizes skipping a read.
class RouteStorageFaultV1 final {
  friend class AsyncPartitionStorageOwnerV1;
  friend class Grc2RouteOutboxV1;
  std::mutex publication_;
  std::atomic<bool> failed_{};
public:
  void notify() noexcept {
    std::lock_guard lock(publication_);
    failed_.store(true,std::memory_order_release);
  }
  [[nodiscard]] bool failed() const noexcept {
    return failed_.load(std::memory_order_acquire);
  }
};

} // namespace gtrader::execution_projection

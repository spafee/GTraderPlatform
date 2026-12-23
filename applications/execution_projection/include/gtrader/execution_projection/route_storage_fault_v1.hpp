#pragma once

#include <gtrader/ems/gro2_sealed_store_v1.hpp>
#include <atomic>
#include <mutex>
#include <utility>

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
  std::unique_ptr<ems::Gro2PayloadWatchV1> watch_;
  std::mutex registration_;
  bool cover(const std::filesystem::path& path,const ems::Gro2PrefixCutV1& cut) {
    if (!watch_) return !failed();
    std::lock_guard lock(registration_);
    if (!watch_->cover(path,cut)) notify();
    return !failed();
  }
  // Storage worker only. Poll before acquiring the publication lock.
  bool observe() noexcept {
    if (watch_ && !watch_->unchanged()) notify();
    return !failed();
  }
public:
  RouteStorageFaultV1()=default;
  explicit RouteStorageFaultV1(std::unique_ptr<ems::Gro2PayloadWatchV1> watch)
      :failed_(!watch),watch_(std::move(watch)) {}
  void notify() noexcept {
    std::lock_guard lock(publication_);
    failed_.store(true,std::memory_order_release);
  }
  [[nodiscard]] bool failed() const noexcept {
    return failed_.load(std::memory_order_acquire);
  }
};

} // namespace gtrader::execution_projection

#pragma once

#include <gtrader/ems/gro2_sealed_store_v1.hpp>
#include <gtrader/execution_projection/route_storage_monitor_v1.hpp>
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
  std::unique_ptr<RouteStorageMonitorV1::Receiver> monitor_;
  std::mutex registration_;
  bool tracks_payloads() const noexcept {
    return watch_ || (monitor_ && monitor_->coverage_);
  }
  bool cover(const std::filesystem::path& path,const ems::Gro2PrefixCutV1& cut) {
    if (!tracks_payloads()) return !failed();
    std::lock_guard lock(registration_);
    if ((watch_ && !watch_->cover(path,cut)) ||
        (monitor_ && !monitor_->cover(path,cut))) notify();
    return !failed();
  }
  // Storage worker only. Poll before acquiring the publication lock.
  bool observe() noexcept {
    if (failed()) return false;
    if ((watch_ && !watch_->unchanged()) || (monitor_ && !monitor_->connected())) notify();
    return !failed();
  }
  // Same guard for startup, recovery activation, Gateway and completions.
  // Only atomic publication is allowed under the local mutex. The optional
  // cross-process fence is obtained first and released last.
  class Publication final {
    RouteStorageFaultV1* signal_;
    bool fenced_{};
    std::unique_lock<std::mutex> lock_;
  public:
    explicit Publication(RouteStorageFaultV1* signal) noexcept :signal_(signal) {
      if (!signal || !signal->observe()) return;
      if (signal->monitor_) {
        fenced_=signal->monitor_->acquire(signal->watch_.get());
        if (!fenced_) {
          signal->notify();
          return;
        }
      }
      lock_=std::unique_lock(signal->publication_);
    }
    explicit operator bool() const noexcept {
      return !signal_ || (lock_.owns_lock() && !signal_->failed());
    }
    ~Publication() {
      if (lock_.owns_lock()) lock_.unlock();
      if (fenced_ && !signal_->monitor_->release()) signal_->notify();
    }
  };
public:
  RouteStorageFaultV1()=default;
  explicit RouteStorageFaultV1(std::unique_ptr<RouteStorageMonitorV1::Receiver> monitor)
      :failed_(!monitor || monitor->requires_local_watch()),monitor_(std::move(monitor)) {}
  explicit RouteStorageFaultV1(std::unique_ptr<ems::Gro2PayloadWatchV1> watch)
      :failed_(!watch),watch_(std::move(watch)) {}
  RouteStorageFaultV1(std::unique_ptr<RouteStorageMonitorV1::Receiver> monitor,
                      std::unique_ptr<ems::Gro2PayloadWatchV1> watch)
      :failed_(!monitor || !watch),watch_(std::move(watch)),monitor_(std::move(monitor)) {}
  void notify() noexcept {
    std::lock_guard lock(publication_);
    failed_.store(true,std::memory_order_release);
  }
  [[nodiscard]] bool failed() const noexcept {
    return failed_.load(std::memory_order_acquire);
  }
};

} // namespace gtrader::execution_projection

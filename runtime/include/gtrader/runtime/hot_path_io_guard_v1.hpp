#pragma once

#include <atomic>
#include <cstdint>

namespace gtrader::runtime {

// Thread-local marker for explicitly wired offline owner callbacks. This is
// not a syscall interceptor for arbitrary code.
class HotPathIoScopeV1 {
public:
  HotPathIoScopeV1() noexcept;
  ~HotPathIoScopeV1() noexcept;
  HotPathIoScopeV1(const HotPathIoScopeV1&)=delete;
  HotPathIoScopeV1& operator=(const HotPathIoScopeV1&)=delete;
  [[nodiscard]] static bool active() noexcept;
};

class GuardedStoragePortV1 {
  void* context_{};
  bool (*perform_)(void*) noexcept{};
  std::atomic<std::uint64_t> denied_{};
public:
  GuardedStoragePortV1(void* context,bool (*perform)(void*) noexcept)
      :context_(context),perform_(perform) {}
  [[nodiscard]] bool try_perform() noexcept;
  [[nodiscard]] std::uint64_t denied_attempts() const noexcept {
    return denied_.load(std::memory_order_relaxed);
  }
};

} // namespace gtrader::runtime

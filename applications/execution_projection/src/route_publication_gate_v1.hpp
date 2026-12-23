#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <new>
#include <sys/mman.h>

namespace gtrader::execution_projection::detail {

// Offline, fork-inherited veto. The provider issues one ordinal after
// inspecting coverage. The owner consumes it once, inside the existing
// permit fence. A pending veto and admission compete on the same word.
class RoutePublicationGateV1 final {
  using Word=std::uint64_t;
  static constexpr Word offered=1, publishing=2, revoked=Word{1}<<63;
  static constexpr Word limit=(revoked-1)>>2;
  std::atomic<Word> state_{};
  RoutePublicationGateV1()=default;
public:
  // Only the mapped word is shared across processes. Each process owns
  // its own reference counts and unmaps only its own virtual mapping.
  static std::shared_ptr<RoutePublicationGateV1> create() {
    if constexpr (!std::atomic<Word>::is_always_lock_free) return {};
    void* area=::mmap(nullptr,sizeof(RoutePublicationGateV1),PROT_READ|PROT_WRITE,
                      MAP_SHARED|MAP_ANON,-1,0);
    if (area==MAP_FAILED) return {};
    return {::new(area) RoutePublicationGateV1,[](RoutePublicationGateV1* gate) {
      ::munmap(gate,sizeof(RoutePublicationGateV1));
    }};
  }
  [[nodiscard]] bool issue(Word sequence) noexcept {
    if (!sequence || sequence>limit) return false;
    Word prior=(sequence-1)<<2;
    return state_.compare_exchange_strong(prior,(sequence<<2)|offered);
  }
  [[nodiscard]] bool enter(Word sequence) noexcept {
    if (!sequence || sequence>limit) return false;
    Word issued=(sequence<<2)|offered;
    return state_.compare_exchange_strong(issued,(sequence<<2)|publishing);
  }
  [[nodiscard]] bool leave(Word sequence) noexcept {
    if (!sequence || sequence>limit) return false;
    Word active=(sequence<<2)|publishing;
    if (state_.compare_exchange_strong(active,sequence<<2)) return true;
    // Reporting can race the queue handoff. Never clear a pending veto.
    Word draining=(sequence<<2)|publishing|revoked;
    return state_.compare_exchange_strong(draining,(sequence<<2)|revoked);
  }
  // False leaves the veto latched. Retry only to observe drainage. A
  // publisher dying inside the fence cannot be inferred to have completed.
  [[nodiscard]] bool revoke() noexcept {
    return !(state_.fetch_or(revoked)&publishing);
  }
  [[nodiscard]] bool vetoed() const noexcept {
    return (state_.load()&revoked)!=0;
  }
};
} // namespace gtrader::execution_projection::detail

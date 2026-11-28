#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

namespace gtrader::runtime {
namespace {
thread_local unsigned scope_depth{};
}
HotPathIoScopeV1::HotPathIoScopeV1() noexcept { ++scope_depth; }
HotPathIoScopeV1::~HotPathIoScopeV1() noexcept { --scope_depth; }
bool HotPathIoScopeV1::active() noexcept { return scope_depth!=0; }
bool GuardedStoragePortV1::try_perform() noexcept {
  if (HotPathIoScopeV1::active()) {
    denied_.fetch_add(1,std::memory_order_relaxed);
    return false;
  }
  return perform_ && perform_(context_);
}
} // namespace gtrader::runtime

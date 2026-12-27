#pragma once
#include <gtrader/execution_projection/counter_checkpoint_v1.hpp>
#include <gtrader/execution_projection/memory_business_group_v1.hpp>

namespace gtrader::execution_projection::counter {
// All owners, archived readers and checkpoint workers in the process share
// these credits. Logical admission limits; no RSS estimate is a guarantee.
class CounterResourcesV1 {
  using Pool=MemoryBusinessGroupV1::Replay::BudgetPool;
  Pool memory_,disk_;
public:
  struct Plan {
    U segments,segment_bytes,queue_rows,route_bytes,index_entry_bytes;
    CounterCheckpointV1::Budget checkpoint;
  };
  struct Lease {
    std::shared_ptr<const void> working,storage;
    U owner_bytes{},memory_bytes{},disk_bytes{};
    explicit operator bool() const {return working && storage;}
  };
  explicit CounterResourcesV1(U ram,U disk):memory_(ram),disk_(disk){}
  const Pool& readers() const {return memory_;}
  U storage_left() const {return disk_.available();}
  // Keep this lease through the last asynchronous use. The disk allocation
  // covers a native source, one interval or final tail and three images.
  // Source custody after export needs separate retained storage credits.
  Lease admit(const Plan& p) const {
    const auto& c=p.checkpoint;
    if (runtime::HotPathIoScopeV1::active() || !p.segment_bytes || !p.segments ||
        !p.queue_rows || !p.route_bytes || !p.index_entry_bytes || !c.index_entries ||
        !c.checkpoint_bytes || !c.records || p.segments>UINT64_MAX/p.segment_bytes ||
        p.index_entry_bytes>UINT64_MAX/c.index_entries) return {};
    const auto owner=p.segments*p.segment_bytes;
    constexpr auto stride=runtime::owner_frame_header_and_trailer_v1+8*CounterCodecV1::width;
    const __uint128_t bytes=__uint128_t(owner)+p.route_bytes+p.index_entry_bytes*c.index_entries+
        __uint128_t(2)*c.checkpoint_bytes+
        __uint128_t(p.queue_rows)*sizeof(runtime::OwnerRecordV1<CounterEventV1,CounterViewV1>);
    const __uint128_t space=__uint128_t(2)*stride*c.records+__uint128_t(3)*c.checkpoint_bytes;
    if (bytes>memory_.available() || space>disk_.available()) return {};
    auto ram=memory_.reserve(U(bytes));
    if (!ram) return {};
    auto disk=disk_.reserve(U(space));
    if (!disk) return {};
    return {std::move(ram),std::move(disk),owner,U(bytes),U(space)};
  }
};
}

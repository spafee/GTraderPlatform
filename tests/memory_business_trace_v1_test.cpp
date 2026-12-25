#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include "memory_thread_io.hpp"
#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <semaphore>
#include <unistd.h>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations;
}

namespace {
using namespace gtrader;
using namespace execution_projection;
using namespace std::chrono_literals;
using Group=MemoryBusinessGroupV1;
using Step=BusinessStepV1;
using Kind=MemoryRouteKindV1;
using Fact=MemoryRouteFactV1;
using Dispatch=CounterDispatchV1;
using Side=contracts::Side;

struct PendingSync {
  std::binary_semaphore written{0},resume{0};
  bool first=true;
  static int sync(void* context,int fd) noexcept {
    auto& self=*static_cast<PendingSync*>(context);
    if (self.first) {
      self.first=false;
      self.written.release();
      assert(self.resume.try_acquire_for(30s));
    }
    return ::fsync(fd);
  }
};

void exercise(const std::filesystem::path& dir) {
  test::MemoryFixture f;
  BusinessPartitionV1 a{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
      f.strategy,f.reference,902,1,802,86,8,91,43,4,{}};
  a.strategy.lots=8;
  auto b=a;
  b.scope.account_id=b.strategy.account=b.reference.book.account_id=20;
  b.scope.partition_key=8;
  b.strategy.intent_id_base=200;
  b.strategy.side=Side::Sell;
  b.strategy.threshold_ticks=98;
  b.strategy.lots=4;
  ++b.order;
  ++b.reservation;
  ++b.plan;
  BusinessGroupConfigV1 c{{1,99,7,11},{a,b},{5,{{1,10,20,7,99}}},{7,99,99,11,5},95,12,32};
  c.active_slots=2;
  c.generation_orders=2;
  const auto& scope=a.scope;
  PendingSync primary,mirror;
  auto owner=Group::start(c,dir/"primary.goa",{&primary,nullptr,PendingSync::sync});
  assert(owner && owner->start_replica(dir/"replica.goa",{&mirror,nullptr,PendingSync::sync}));
  FencedCounterV1 end(scope,8,4,64);
  auto grant=end.activate(*end.cut(),1,0,1);
  assert(grant && primary.written.try_acquire_for(10s) && mirror.written.try_acquire_for(10s));
  const bool trace=std::getenv("GTRADER_TRACE_HOT_PATH");
  const bool inject=trace && std::getenv("GTRADER_TRACE_HOT_PATH_INJECT_IO");
  const auto q=f.quote(1);
  constexpr InternalPairV1 pair{95,12,1,5,11,4,99,{902,802,700,200,100,802},{903,803,701,201,201,803}};
  Fact request{},cancel{};
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  test::memory_window(trace,"GTRADER_HOT_BEGIN:business_orders\n");
  if (inject) {
    const int fd=::open("/dev/null",O_RDONLY|O_CLOEXEC);
    assert(fd>=0 && ::close(fd)==0);
  }
  assert(owner->quote(0,q,105,105)==Step::Reserved && owner->quote(1,q,105,105)==Step::Reserved);
  assert(owner->confirm(0,1,pair,106)==Step::Matched && owner->confirm(0,1,pair,106)==Step::Replay);
  assert(owner->submit(0,106,request)==Step::Submitted && request.lots==4);
  assert(end.try_command(*grant,1,scope,request,{100,101,105,10},106)==Dispatch::Applied);
  assert(owner->quote(1,f.quote(2),107,107)==Step::Reserved);
  const auto next=owner->order_lane(1,1);
  assert(next && owner->generation()==c.group.generation+1 && owner->withdraw(*next,107)==Step::Withdrawn);
  test::memory_window(trace,"GTRADER_HOT_END:business_orders\n");
  const auto& p=request.plan;
  Fact accepted{0,Kind::Accepted,p,1,2,701};
  Fact fill{0,Kind::Fill,p,1,3,702,501,0,2,99};
  Fact cancelled{0,Kind::Cancelled,p,1,4,703,0,950,2};
  Fact late{0,Kind::Fill,p,1,5,704,502,0,1,98};
  execution::ExecutionCorrectionV2 replace{901,1,7,91,43,1,1001,702,{1,7,31,501},0,1,
      execution::CorrectionKindV2::Replace,{1,91,7,43,901},{1,90,7,42,702},
      contracts::ReplacementTradeV2{10,99,Side::Buy,902,1,1,97}};
  const auto report=[&](const Fact& fact,std::uint64_t now) {
    assert(end.try_report(scope,fact)==Dispatch::Applied);
    assert(owner->report(0,scope,fact,now)==Step::Reported);
  };
  test::memory_window(trace,"GTRADER_HOT_BEGIN:business_reports\n");
  report(accepted,108);
  report(fill,109);
  assert(owner->cancel(0,950,110,cancel)==Step::CancelRequested);
  assert(end.try_command(*grant,1,scope,cancel,{},110)==Dispatch::Applied);
  report(cancelled,111);
  assert(owner->close_day(20241129,112)==Step::DayClosed);
  report(late,113);
  assert(owner->correct(0,replace,114)==Step::Corrected && owner->correct(0,replace,114)==Step::Replay);
  test::memory_window(trace,"GTRADER_HOT_END:business_reports\n");
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
  assert(owner->balance(0)->position==6 && owner->balance(0)->reserved==2 &&
         !owner->archive_progress().local.confirmed && !owner->replica_progress()->local.confirmed);
  assert(end.revoke(*grant) && end.history()->facts().size()==6);
  primary.resume.release();
  mirror.resume.release();
  auto sealed=owner->finish();
  auto copy=owner->finish_replica();
  assert(sealed && copy && sealed->file.crc32==copy->file.crc32 &&
         sealed->cut.attempted==copy->cut.attempted && sealed->file.inode!=copy->file.inode);
}
}

int main() {
  char dir[]="/tmp/gtrader-business-trace-XXXXXX";
  assert(::mkdtemp(dir));
  exercise(dir);
  std::filesystem::remove_all(dir);
}

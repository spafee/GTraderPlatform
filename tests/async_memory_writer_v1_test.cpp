#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include "memory_thread_io.hpp"
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <cstdlib>
#include <fcntl.h>
#include <gtrader/execution_projection/async_memory_writer_v1.hpp>
#include <cassert>
#include <chrono>
#include <semaphore>
#include <unistd.h>

using namespace gtrader;
using namespace execution_projection;
using Mode=MemorySidecarOpenModeV1;
using State=AsyncMemoryWriterV1::State;
using namespace std::chrono_literals;

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations;
}
namespace {
struct Pause {
  std::binary_semaphore entered{0},resume{0};
  bool fail;
  unsigned calls{};
  static int sync(void* ptr,int fd) noexcept {
    auto& p=*static_cast<Pause*>(ptr);
    if (++p.calls==1) {
      p.entered.release();
      assert(p.resume.try_acquire_for(10s));
      if (p.fail) return -1;
    }
    return ::fsync(fd);
  }
};
void exercise(const std::filesystem::path& path,bool fail) {
  test::MemoryFixture f;
  InMemoryExecutionV1 owner(f.scope,256,f.stream,31,f.initial,f.orders,f.slots,16,
      f.strategy,f.reference,MemoryProtectionV1{20241128});
  const auto scope=owner.protected_scope().value();
  {
    AsyncMemoryWriterV1 early(owner,path,Mode::CreateNew);
    assert(!early.finish() && early.state()==State::Failed);
    assert(!std::filesystem::exists(path) && !std::filesystem::exists(path.string()+".head"));
  }
  SimulatedCounterV1 empty(scope,256,2,16);
  assert(empty.fence_and_close({0,0,1,0,{1,10,7,99,20241128,31,90,7,42}}));
  assert(owner.start_empty(empty,99)==MemoryRecoveryV1::Ready);
  Pause pause{};
  pause.fail=fail;
  AsyncMemoryWriterV1 writer(owner,path,Mode::CreateNew,{&pause,nullptr,Pause::sync});
  const auto deadline=std::chrono::steady_clock::now()+10s;
  while (writer.state()==State::Starting && std::chrono::steady_clock::now()<deadline)
    std::this_thread::yield();
  assert(writer.state()==State::Running);
  std::array<MemoryRouteFactV1,f.count> orders{};
  assert(owner.try_route(f.quote(1),105,orders[0])==InMemoryExecutionStatusV1::HandedOff);
  assert(pause.entered.try_acquire_for(10s));
  const bool trace=!fail && std::getenv("GTRADER_TRACE_HOT_PATH");
  const bool inject=trace && std::getenv("GTRADER_TRACE_HOT_PATH_INJECT_IO");
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  test::memory_window(trace,"GTRADER_HOT_BEGIN:memory_execution\n");
  {
    runtime::HotPathIoScopeV1 hot;
    if (inject) {
      const int fd=::open("/dev/null",O_RDONLY|O_CLOEXEC);
      assert(fd>=0 && ::close(fd)==0);
    }
    assert(!writer.finish());
    for (std::size_t i=1;i<f.count;++i)
      assert(owner.try_route(f.quote(i+1),105+i,orders[i])==InMemoryExecutionStatusV1::HandedOff);
  }
  test::memory_window(trace,"GTRADER_HOT_END:memory_execution\n");
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
  assert(owner.delivered()==0 && owner.pending()==f.count && owner.reserved_lots()==256);
  assert(!writer.progress().confirmed && !writer.progress().verified);
  pause.resume.release();
  assert(writer.finish()==!fail);
  const auto progress=writer.progress();
  assert(progress.confirmed==(fail ? 0 : f.count) && progress.verified==progress.confirmed);
  if (fail) {
    assert(writer.state()==State::Failed && owner.sidecar_failed() &&
           !owner.delivered() && owner.pending()==f.count && owner.reserved_lots()==256);
    return;
  }
  assert(writer.state()==State::Drained && owner.delivered()==f.count && !owner.pending());
  {
    // The file is ahead of a fresh owner, even though their scopes match.
    InMemoryExecutionV1 fresh(f.scope,256,f.stream,31,f.initial,f.orders,f.slots,16,
        f.strategy,f.reference,MemoryProtectionV1{20241128});
    SimulatedCounterV1 initial(scope,256,2,16);
    assert(initial.fence_and_close({0,0,1,0,{1,10,7,99,20241128,31,90,7,42}}));
    assert(fresh.start_empty(initial,99)==MemoryRecoveryV1::Ready);
    AsyncMemoryWriterV1 wrong(fresh,path,Mode::RecoverExisting);
    assert(!wrong.finish() && wrong.state()==State::Failed);
    assert(!fresh.sidecar_failed() && !fresh.pending() && !fresh.delivered());
  }
  MemorySidecarV1 reader(path,scope,Mode::RecoverExisting);
  const auto facts=reader.facts();
  assert(reader.healthy() && facts.size()==f.count);
  for (std::size_t i=0;i<f.count;++i) {
    orders[i].delivery_sequence=i+1;
    assert(facts[i]==orders[i]);
  }
}
}
int main() {
  for (bool gap:{false,true}) {
    runtime::AsyncArchiveWorkerV1 worker;
    worker.start([gap](auto& sink) {
      assert(sink.confirm(0,4));
      assert(!sink.confirm(gap ? 5 : 4,gap ? 6 : 3));
      return true;
    });
    worker.join();
    const auto p=worker.progress();
    assert(p.state==State::Failed && p.confirmed==4 && !p.verified);
  }
  char root[]="/tmp/gtrader-async-XXXXXX";
  assert(::mkdtemp(root));
  exercise(std::filesystem::path(root)/"normal",false);
  exercise(std::filesystem::path(root)/"failed",true);
  std::filesystem::remove_all(root);
}

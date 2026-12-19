#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <sys/resource.h>

using namespace gtrader;
using Status=execution_projection::InMemoryExecutionStatusV1;

int main() {
  test::MemoryFixture f;
  auto owner=f.make();
  assert(owner.healthy() && owner.bind_consumer());
  // Warm the code on a separate instance. Check the whole single-thread
  // process, including any synchronous I/O charged to it by the OS.
  auto warm=f.make();
  f.submit_all(warm);
  struct rusage before{},after{};
  assert(::getrusage(RUSAGE_SELF,&before)==0);
  f.submit_all(owner);
  assert(::getrusage(RUSAGE_SELF,&after)==0 &&
         before.ru_majflt==after.ru_majflt &&
         before.ru_inblock==after.ru_inblock &&
         before.ru_oublock==after.ru_oublock);
  assert(owner.completed_commands()==f.count && owner.pending()==f.count);
  for (std::uint64_t i=1;i<=f.count;++i) {
    const auto* item=owner.front();
    assert(item && item->quote==f.quote(i) && item->evaluation_time_ns==104+i &&
           item->plan.intent_id==99+i && item->source_sequence==i+1 &&
           item->fill.execution_id==601+i && item->position_lots==4*static_cast<std::int64_t>(i) &&
           !item->reserved_lots && item->executed_lots==4 && owner.discard_front());
  }
  assert(!owner.pending() && !owner.front() &&
         owner.try_quote(f.quote(f.count+1),170)==Status::SlotsExhausted);
  auto no_signal=f.quote(1);
  no_signal.ask_ticks=101;
  auto limited=f.make(1);
  assert(limited.bind_consumer() &&
         limited.try_quote(no_signal,105)==Status::NoSignal && !limited.pending() &&
         limited.try_quote(no_signal,120)==Status::Replay &&
         limited.try_quote(f.quote(2),106)==Status::MemoryApplied &&
         limited.try_quote(f.quote(3),107)==Status::Backpressure &&
         limited.completed_commands()==1 && limited.pending()==1 &&
         limited.front()->plan.intent_id==101 && limited.front()->plan.plan_id==86 &&
         limited.discard_front());
  // A queue stall cannot refresh the quote. A new attempt needs a fresh clock.
  assert(limited.try_quote(f.quote(3),120)==Status::Faulted &&
         !limited.healthy() && !limited.pending() && limited.completed_commands()==1);
  auto delayed=f.make(1);
  assert(delayed.bind_consumer() && delayed.try_quote(f.quote(1),105)==Status::MemoryApplied &&
         delayed.try_quote(f.quote(2),106)==Status::Backpressure && delayed.discard_front() &&
         delayed.try_quote(f.quote(2),107)==Status::MemoryApplied &&
         delayed.front()->position_lots==8);
  auto conflict=f.make();
  assert(conflict.try_quote(f.quote(1),105)==Status::MemoryApplied &&
         conflict.try_quote(no_signal,105)==Status::Faulted &&
         conflict.pending()==1 && conflict.completed_commands()==1);
  auto gap=f.make();
  assert(gap.try_quote(f.quote(2),106)==Status::Faulted && !gap.pending());
  auto risk=f.make(2,3);
  assert(risk.try_quote(f.quote(1),105)==Status::RiskRejected &&
         risk.healthy() && !risk.completed_commands() && !risk.pending());
  auto small=f;
  small.orders.front().lots=3;
  auto next=small.make();
  assert(next.bind_consumer() && next.try_quote(f.quote(1),105)==Status::RiskRejected &&
         next.try_quote(f.quote(1),105)==Status::Replay &&
         next.try_quote(f.quote(2),106)==Status::MemoryApplied && next.pending()==1 &&
         next.front()->command_sequence==2 && next.front()->source_sequence==2 &&
         next.front()->plan.plan_id==87 && next.front()->position_lots==4);
  f.slots[1].execution_id=f.slots[0].execution_id;
  assert(!f.make().healthy());
}

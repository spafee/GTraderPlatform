#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include "memory_thread_io.hpp"
#include <gtrader/execution_projection/counter_strategy_directory_v1.hpp>
#include <gtrader/execution_projection/leased_counter_v1.hpp>
#include <gtrader/execution_projection/async_memory_writer_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <new>
#include <semaphore>
#include <span>
#include <string_view>
#include <thread>
#include <unistd.h>

namespace gtrader::test {
extern thread_local bool count_owner_allocations;
extern thread_local std::size_t owner_allocations,owner_deallocations;
}

namespace {
using namespace gtrader;
using namespace execution_projection;
using Receive=SimulatedCounterV1::Receive;
using Status=InMemoryExecutionStatusV1;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using Mode=MemorySidecarOpenModeV1;
using Step=MemorySidecarStepV1;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};

Fact report(const Fact& order,Kind kind,std::uint64_t sequence,
            std::uint64_t lots=0,std::uint64_t cancel=0) {
  return {0,kind,order.plan,order.quote_sequence,sequence,700+sequence,
          kind==Kind::Fill ? 600+sequence : 0,cancel,lots,kind==Kind::Fill ? 99 : 0};
}

void verify_probe() {
  using namespace gtrader::test;
  constexpr std::align_val_t alignment{64};
  count_owner_allocations=true;
  void* volatile scalar=::operator new(16);
  void* volatile array=::operator new[](16);
  void* volatile aligned=::operator new(64,alignment);
  void* volatile aligned_array=::operator new[](64,alignment);
  ::operator delete(scalar);
  ::operator delete[](array);
  ::operator delete(aligned,alignment);
  ::operator delete[](aligned_array,alignment);
  count_owner_allocations=false;
  assert(owner_allocations==4 && owner_deallocations==4);
}

struct Pause {
  std::binary_semaphore reached{0},proceed{0};
  std::size_t syncs{};  // Storage thread only until joined.
  void wait_for_owner() {
    reached.release();
    assert(proceed.try_acquire_for(std::chrono::seconds(10)));
  }
  void wait_for_storage() {
    assert(reached.try_acquire_for(std::chrono::seconds(10)));
  }
  static int sync(void* context,int fd) noexcept {
    auto& pause=*static_cast<Pause*>(context);
    if (!pause.syncs++) pause.wait_for_owner();
    return ::fsync(fd);
  }
};

void verify_saved(const std::filesystem::path& path,std::span<const Fact> expected) {
  MemorySidecarV1 reopened(path,scope,Mode::RecoverExisting);
  const auto saved=reopened.facts();
  assert(reopened.healthy() && saved.size()==expected.size());
  for (std::size_t i=0;i<expected.size();++i) {
    auto item=expected[i];
    item.delivery_sequence=i+1;
    assert(saved[i]==item);
  }
}

// Fill every reserved slot without even constructing a storage consumer.
void zero_ack_generation(const std::filesystem::path& path) {
  test::MemoryFixture f;
  constexpr auto count=test::MemoryFixture::count;
  InMemoryExecutionV1 owner(f.scope,4*count,f.stream,31,f.initial,f.orders,f.slots,8,
      f.strategy,f.reference,MemoryProtectionV1{20241128,1,0});
  SimulatedCounterV1 empty(scope,4*count,1,1);
  assert(empty.fence_and_close({0,0,1,0,account}));
  assert(owner.start_empty(empty,99)==MemoryRecoveryV1::Ready);
  std::array<Fact,8*count> expected{};
  assert(owner.storage_capacity()==expected.size());
  std::uint64_t seq=1;
  for (std::size_t i=0;i<count;++i) {
    auto* row=expected.data()+8*i;
    assert(owner.try_route(f.quote(i+1),105+i,row[0])==Status::HandedOff);
    const auto apply=[&](int index,Fact item) {
      assert(owner.try_report(scope,item)==Status::ReportApplied);
      row[index]=item;
    };
    apply(1,report(row[0],Kind::Accepted,++seq));
    assert(owner.try_cancel(row[0].plan.plan_id,10000+i,row[2])==Status::CancelRequested);
    apply(3,report(row[0],Kind::Cancelled,++seq,4,10000+i));
    for (int k=4;k<8;++k) apply(k,report(row[0],Kind::Fill,++seq,1));
    assert(!owner.delivered() && !owner.throttled() && owner.pending()==8*(i+1));
    assert(owner.reserved_lots()==0 && owner.position_lots()==static_cast<std::int64_t>(4*(i+1)));
  }
  Fact extra{};
  assert(owner.try_route(f.quote(count+1),105+count,extra)==Status::SlotsExhausted);
  AsyncMemoryWriterV1 writer(owner,path,Mode::CreateNew);
  assert(writer.finish() && writer.state()==AsyncMemoryWriterV1::State::Drained);
  assert(!owner.pending() && owner.delivered()==expected.size());
  MemorySidecarV1 reopened(path,scope,Mode::RecoverExisting);
  assert(reopened.healthy() && reopened.facts().size()==expected.size());
  for (std::size_t i=0;i<expected.size();++i) {
    expected[i].delivery_sequence=i+1;
    assert(reopened.facts()[i]==expected[i]);
  }
}

void drain_after_stall(const std::filesystem::path& path) {
  test::MemoryFixture f;
  MemoryProtectionV1 policy=MemoryProtectionV1{20241128,2,0}.as_storage_control();
  policy.consume_throttled_quotes=true;
  InMemoryExecutionV1 owner(f.scope,12,f.stream,31,f.initial,f.orders,f.slots,24,
      f.strategy,f.reference,policy);
  SimulatedCounterV1 counter(scope,12,3,16);
  assert(counter.fence_and_close({0,0,1,0,account}) && owner.start_empty(counter,99)==MemoryRecoveryV1::Ready);
  std::array<Fact,13> expected{};
  auto& first=expected[0];
  auto& second=expected[1];
  assert(owner.try_route(f.quote(1),105,first)==Status::HandedOff && first.plan.plan_id==86);
  // Exercise an idle writer's clean stop and a drained writer's file loss
  // under the same owner probes. Keep all storage outside the window.
  InMemoryExecutionV1 stopped(f.scope,12,f.stream,31,f.initial,f.orders,f.slots,24,
      f.strategy,f.reference,policy);
  SimulatedCounterV1 unused(scope,12,3,16);
  assert(unused.fence_and_close({0,0,1,0,account}) &&
         stopped.start_empty(unused,99)==MemoryRecoveryV1::Ready);
  InMemoryExecutionV1 failed(f.scope,12,f.stream,31,f.initial,f.orders,f.slots,24,
      f.strategy,f.reference,MemoryProtectionV1{20241128}.as_storage_control());
  SimulatedCounterV1 empty(scope,12,3,16);
  Fact sent{};
  assert(empty.fence_and_close({0,0,1,0,account}) &&
         failed.start_empty(empty,99)==MemoryRecoveryV1::Ready);
  assert(failed.try_route(f.quote(1),105,sent)==Status::HandedOff);
  Pause pause;
  std::thread storage([&] {
    {
      MemorySidecarV1 writer(path.string()+".stopped",scope,Mode::CreateNew);
      assert(writer.consume_one(stopped)==Step::Empty);
    }
    {
      const auto other=path.string()+".idle";
      MemorySidecarV1 writer(other,scope,Mode::CreateNew);
      assert(writer.consume_one(failed)==Step::Stored && !failed.pending());
      std::filesystem::rename(other,other+".old");
      assert(!writer.healthy() && writer.consume_one(failed)==Step::Failed);
    }
    {
      MemorySidecarV1 writer(path,scope,Mode::CreateNew,{&pause,nullptr,Pause::sync});
      for (std::size_t i=0;i<expected.size();++i) {
        assert(writer.consume_one(owner)==Step::Stored);
        // Stop once just above low water, then again after reaching it.
        if (i==9 || i==10) pause.wait_for_owner();
      }
      assert(writer.consume_one(owner)==Step::Empty && writer.healthy());
    }
    verify_saved(path,expected);
  });

  const bool trace=std::getenv("GTRADER_TRACE_HOT_PATH")!=nullptr;
  const bool inject=trace && std::getenv("GTRADER_TRACE_HOT_PATH_INJECT_IO");
  pause.wait_for_storage();
  assert(!owner.delivered() && owner.pending()==1 && !owner.throttled());
  // All rendezvous and file operations stay outside the measured owner path.
  Fact refused{};
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  test::memory_window(trace,"GTRADER_HOT_BEGIN:protected_reports\n");
  {
    runtime::HotPathIoScopeV1 hot;
    if (inject) {
      const int fd=::open("/dev/null",O_RDONLY|O_CLOEXEC);
      assert(fd>=0 && ::close(fd)==0);
    }
    assert(stopped.sidecar_stopped() && !stopped.sidecar_failed());
    assert(stopped.try_route(f.quote(1),105,refused)==Status::SidecarStopped && refused==Fact{});
    assert(stopped.remaining_quote_capacity()==f.strategy.max_sequence &&
           !stopped.pending() && !stopped.protected_slots() && stopped.reserved_lots()==0);
    assert(failed.try_route(f.quote(2),106,refused)==Status::SidecarFault && refused==Fact{});
    Fact cancel{};
    assert(failed.try_cancel(86,91,cancel)==Status::CancelRequested);
    assert(failed.try_report(scope,report(sent,Kind::Cancelled,2,4,91))==Status::ReportApplied);
    const auto late=report(sent,Kind::Fill,3,1);
    assert(failed.try_report(scope,late)==Status::ReportApplied);
    assert(failed.try_report(scope,late)==Status::Replay);
    assert(failed.delivered()==1 && failed.pending()==3 && failed.position_lots()==1 &&
           failed.reserved_lots()==3 && failed.sidecar_failed());
    assert(owner.try_route(f.quote(2),106,second)==Status::HandedOff && second.plan.plan_id==87);
    // Eight free slots and four lots of risk remain. Only high water blocks order three.
    assert(owner.throttled() && owner.pending()==2 && owner.protected_slots()==14 &&
           owner.reserved_lots()==8);
    assert(owner.try_route(f.quote(3),107,refused)==Status::QuoteSkipped && refused==Fact{});
    assert(owner.remaining_quote_capacity()==f.strategy.max_sequence-3);
    assert(owner.pending()==2 && owner.protected_slots()==14 && owner.reserved_lots()==8);
    const auto apply=[&](std::size_t index,Fact fact) {
      expected[index]=fact;
      assert(owner.try_report(scope,fact)==Status::ReportApplied);
    };
    apply(2,report(first,Kind::Accepted,2));
    apply(3,report(first,Kind::Fill,3,1));
    assert(owner.try_report(scope,expected[3])==Status::Replay);
    assert(owner.try_cancel(86,91,expected[4])==Status::CancelRequested);
    assert(owner.try_cancel(86,91,refused)==Status::Replay && refused==Fact{});
    apply(5,report(first,Kind::Cancelled,4,3,91));
    assert(owner.position_lots()==1 && owner.reserved_lots()==7);
    for (std::uint64_t i=5;i<=7;++i) apply(i+1,report(first,Kind::Fill,i,1));
    apply(9,report(second,Kind::Accepted,8));
    apply(10,report(second,Kind::Fill,9,4));
    assert(owner.try_report(scope,expected[10])==Status::Replay);
    assert(owner.try_route(f.quote(1),108,refused)==Status::Replay && refused==Fact{});
    assert(owner.position_lots()==8 && owner.reserved_lots()==0 &&
           owner.completed_commands()==2 && !owner.protected_slots() &&
           !owner.delivered() && owner.pending()==11 && owner.throttled());
  }
  test::memory_window(trace,"GTRADER_HOT_END:protected_reports\n");
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
  pause.proceed.release();
  pause.wait_for_storage();
  assert(owner.delivered()==10 && owner.pending()==1 && owner.throttled());
  assert(owner.try_route(f.quote(3),109,refused)==Status::Replay && refused==Fact{});
  pause.proceed.release();
  pause.wait_for_storage();
  assert(owner.delivered()==11 && !owner.pending() && !owner.throttled());
  assert(owner.try_route(f.quote(3),110,refused)==Status::Replay && refused==Fact{});
  assert(owner.try_route(f.quote(4),110,expected[11])==Status::HandedOff &&
         expected[11].plan.plan_id==88 && expected[11].quote_sequence==4);
  expected[12]=report(expected[11],Kind::Fill,10,4);
  assert(owner.try_report(scope,expected[12])==Status::ReportApplied && owner.throttled());
  pause.proceed.release();
  storage.join();
  assert(pause.syncs==13 && owner.delivered()==13 && !owner.pending() &&
         owner.position_lots()==12 && owner.reserved_lots()==0 &&
         !owner.throttled() && !owner.sidecar_failed() && owner.healthy());
}

void late_fill_moves_batch_resume_boundary(const std::filesystem::path& path) {
  test::MemoryFixture f;
  // Two four-lot orders can spend every slot on submits, accepts,
  // cancellation requests, confirmations and single-lot late fills.
  InMemoryExecutionV1 owner(f.scope,12,f.stream,31,f.initial,f.orders,f.slots,16,
      f.strategy,f.reference,MemoryProtectionV1{20241128,4,1}.as_storage_control());
  SimulatedCounterV1 empty(scope,12,3,16);
  assert(empty.fence_and_close({0,0,1,0,account}) &&
         owner.start_empty(empty,99)==MemoryRecoveryV1::Ready);
  std::array<Fact,18> expected{};
  const auto apply=[&](std::size_t i,Fact fact) {
    expected[i]=fact;
    assert(owner.try_report(scope,fact)==Status::ReportApplied);
  };
  assert(owner.try_route(f.quote(1),105,expected[0])==Status::HandedOff);
  assert(owner.try_route(f.quote(2),106,expected[1])==Status::HandedOff);
  apply(2,report(expected[0],Kind::Accepted,2));
  apply(3,report(expected[1],Kind::Accepted,3));
  assert(owner.pending()==4 && owner.protected_slots()==12 && owner.throttled());
  Pause pause;
  std::thread storage([&] {
    MemorySidecarV1 writer(path,scope,Mode::CreateNew,{&pause,nullptr,Pause::sync});
    assert(writer.consume_batch(owner,4)==Step::Stored && owner.delivered()==4);
    assert(writer.consume_batch(owner,9)==Step::Stored && owner.delivered()==13);
    for (std::size_t n=13;n<=15;++n) {
      assert(owner.delivered()==n);
      pause.wait_for_owner();
      if (n<15) assert(writer.consume_one(owner)==Step::Stored);
    }
    assert(writer.consume_batch(owner,3)==Step::Stored && owner.delivered()==18);
    assert(writer.consume_one(owner)==Step::Empty && writer.healthy());
  });
  pause.wait_for_storage();
  Fact refused{};
  assert(owner.try_cancel(86,91,expected[4])==Status::CancelRequested);
  assert(owner.try_cancel(87,91,refused)==Status::Unavailable && refused==Fact{});
  assert(owner.try_cancel(87,92,expected[5])==Status::CancelRequested);
  apply(6,report(expected[1],Kind::Cancelled,4,4,92));
  apply(7,report(expected[0],Kind::Cancelled,5,4,91));
  assert(owner.position_lots()==0 && owner.reserved_lots()==8 && owner.protected_slots()==8);
  for (std::size_t i=8;i<15;++i) {
    apply(i,report(expected[i%2],Kind::Fill,i-2,1));
    assert(owner.try_report(scope,expected[i])==Status::Replay);
    assert(owner.pending()==i+1 && owner.protected_slots()==15-i);
  }
  // Order one is complete. Replays cannot take order two's last credit.
  assert(owner.try_cancel(86,91,refused)==Status::Replay && refused==Fact{});
  assert(owner.try_report(scope,expected[6])==Status::Replay);
  assert(!owner.delivered() && owner.pending()==15 && owner.protected_slots()==1 &&
         owner.completed_commands()==1 && owner.position_lots()==7 && owner.reserved_lots()==1);
  pause.proceed.release();
  pause.wait_for_storage();
  assert(owner.pending()==2 && owner.throttled());
  assert(owner.try_route(f.quote(3),107,refused)==Status::Backpressure && refused==Fact{});
  // This new report stays below high water but must move the resume ACK
  // from 14 to 15. There is already physical room to admit another order.
  apply(15,report(expected[1],Kind::Fill,13,1));
  assert(owner.pending()==3 && !owner.protected_slots() && owner.position_lots()==8 &&
         owner.reserved_lots()==0 && owner.completed_commands()==2);
  pause.proceed.release();
  pause.wait_for_storage();
  assert(owner.delivered()==14 && owner.pending()==2 && owner.throttled());
  assert(owner.try_route(f.quote(3),108,refused)==Status::Backpressure && refused==Fact{});
  pause.proceed.release();
  pause.wait_for_storage();
  assert(owner.delivered()==15 && owner.pending()==1 && !owner.throttled());
  auto fresh=f.quote(3);
  fresh.exchange_time_ns+=20;
  fresh.receive_time_ns+=20;
  assert(owner.try_route(fresh,127,expected[16])==Status::HandedOff &&
         expected[16].plan.plan_id==88);
  apply(17,report(expected[16],Kind::Fill,14,4));
  pause.proceed.release();
  storage.join();
  assert(pause.syncs==5 && owner.delivered()==expected.size() && !owner.pending() &&
         owner.position_lots()==12 && owner.reserved_lots()==0 && !owner.protected_slots() &&
         !owner.throttled() && !owner.sidecar_failed() && owner.healthy());
  verify_saved(path,expected);
}

template<class Action>
void measured_stage(std::string_view begin,std::string_view end,Action action) {
  const bool trace=std::getenv("GTRADER_TRACE_HOT_PATH")!=nullptr;
  test::owner_allocations=test::owner_deallocations=0;
  test::count_owner_allocations=true;
  test::memory_window(trace,begin);
  {
    runtime::HotPathIoScopeV1 hot;
    action();
  }
  test::memory_window(trace,end);
  test::count_owner_allocations=false;
  assert(!test::owner_allocations && !test::owner_deallocations);
}

void gateway_receives_before_first_sync(const std::filesystem::path& path,bool bounded) {
  test::MemoryFixture f;
  SimulatedCounterV1 initial(scope,12,3,16),venue(scope,12,64,512);
  MemoryProtectionV1 protection=MemoryProtectionV1{20241128,4,0,5}.as_storage_control();
  if (bounded) protection.quote_capacity=2;
  InMemoryExecutionV1 owner(f.scope,12,f.stream,31,f.initial,f.orders,f.slots,24,
      f.strategy,f.reference,protection);
  const CounterReferenceRangeV1 range{scope,5,100000000000ULL,64,65,301,902,1,802,86};
  assert(range.matches(scope,5,f.strategy.max_sequence,f.slots));
  auto multi=range;
  multi.strategy_count=2;
  multi.dense=true;
  multi.pooled=true;
  const std::array entries{CounterStrategyInstanceV1{1,1,5},CounterStrategyInstanceV1{2,2,5}};
  const auto directory=CounterStrategyDirectoryV1::make(multi,3,7,entries,f.slots);
  assert(directory);
  using A=CounterParentAllocationV1;
  // Same targets and first one-lot execution in two independent fresh
  // sessions. Only the plan with a single owner of child zero can continue.
  const std::array targets{A::Parent{101,entries[0],6},A::Parent{202,entries[1],2}};
  const auto parents=A::make(targets,
      std::array{A::Child{0,entries[1],{{101,4}}},A::Child{1,entries[0],{{101,2},{202,2}}}});
  const auto mixed=A::make(targets,
      std::array{A::Child{0,entries[1],{{101,2},{202,2}}},A::Child{1,entries[0],{{101,4}}}});
  assert(parents && parents->fits(*directory,4) && mixed && mixed->fits(*directory,4));
  const LeasedCounterConfigV1 config{path.string()+".gfe",scope,12,1,
                                     f.strategy,directory,parents};
  const auto anchor=LeasedCounterV1::provision(config);
  assert(anchor);
  assert(initial.fence_and_close({0,0,1,0,account}) &&
         owner.start_empty(initial,99)==MemoryRecoveryV1::Ready);
  assert(!owner.bind_gateway(venue,directory));
  const auto permit=owner.bind_gateway(venue,directory,parents);
  assert(permit);
  SimulatedCounterV1 blank(scope,12,3,16),other(scope,12,64,512);
  InMemoryExecutionV1 uncertain(f.scope,12,f.stream,31,f.initial,f.orders,f.slots,24,
      f.strategy,f.reference,protection);
  assert(blank.fence_and_close({0,0,1,0,account}) &&
         uncertain.start_empty(blank,99)==MemoryRecoveryV1::Ready);
  const auto mixed_permit=uncertain.bind_gateway(other,directory,mixed);
  assert(mixed_permit);
  // The thread starts, semaphores and joins below order every sample.
  // Capture logical time in memory. Format it only after the last ACK.
  unsigned tick=0,first_received=0,filled=0,second_received=0,cancel_received=0,first_ack=0;
  std::array<Fact,9> events{};
  assert(owner.try_route(f.quote(1),105,events[0])==Status::Unavailable);
  assert(owner.try_route(f.quote(1),105,events[0],{1,entries[0]})==Status::Unavailable);
  assert(!owner.pending() && !owner.reserved_lots().value());
  assert(owner.try_route(f.quote(1),105,events[0],{1,entries[1]})==Status::HandedOff &&
         events[0].plan.plan_id==86);
  Fact same{};
  assert(uncertain.try_route(f.quote(1),105,same,{1,entries[1]})==Status::HandedOff &&
         same==events[0]);
  const auto first_handoff=++tick;
  Pause pause;
  std::thread storage([&] {
    {
      MemorySidecarV1 writer(path,scope,Mode::CreateNew,{&pause,nullptr,Pause::sync});
      for (std::size_t i=0;i<events.size();++i) {
        assert(writer.consume_one(owner)==Step::Stored);
        if (!i) first_ack=++tick;
      }
      assert(writer.consume_one(owner)==Step::Empty && writer.healthy());
    }
    verify_saved(path,events);
  });

  // No receiver runs before the first sidecar sync is suspended. Only the
  // gateway consumes requests, and only its confirmed reports reach the owner.
  pause.wait_for_storage();
  const auto paused=++tick;
  std::binary_semaphore reports_ready{0},requests_ready{0};
  std::thread gateway([&] {
    assert(venue.bind_receiver(permit) && other.bind_receiver(mixed_permit));
    // Establish the receiver's thread identity and TLS before tracing.
    // The first actual dequeue and record still run inside the window.
    assert(!owner.on_owner_thread() && !runtime::HotPathIoScopeV1::active());
    Fact first{},second{},cancel{},extra{};
    // Replay the complete command and report stream into the final counter.
    // Rotate send permits outside the measured path while sync is paused.
    LeasedCounterV1 end(config,*anchor,64,512);
    std::uint64_t ref{},original{};
    MemoryDispatchTimeV1 timing{};
    const auto initial_cut=end.cut();
    assert(initial_cut);
    const auto old=end.activate(*initial_cut,0,42,0,100);
    assert(old);
    measured_stage("GTRADER_HOT_BEGIN:gateway_first_receive\n",
                   "GTRADER_HOT_END:gateway_first_receive\n",[&] {
      assert(!owner.delivered() && venue.facts().empty());
      assert(venue.try_receive(106,extra)==Receive::Rejected);
      assert(venue.try_receive(106,first,&original,&timing)==Receive::Accepted && original==100000000001ULL && first==events[0] &&
             venue.facts().size()==1 && venue.facts().front()==first);
      assert(range.reference(first)==100000000000ULL);
      assert(directory->reference(first,1,entries[1])==100000000001ULL);
      assert(directory->lookup(3,7,100000000001ULL)==entries[1]);
      // A valid number from the wrong routing instance must not take this slot.
      assert(end.try_command(*old,1,scope,first,100000000000ULL,ref,timing,107)==CounterDispatchV1::Rejected);
      assert(!ref);
      assert(end.try_command(*old,1,scope,first,original,ref,timing,107)==CounterDispatchV1::Applied);
      assert(ref==100000000001ULL);
      assert(end.try_command(*old,1,scope,first,original,ref,timing,107)==CounterDispatchV1::Replay);
      assert(ref==0);
      first_received=++tick;
      events[1]=report(first,Kind::Accepted,2);
      events[2]=report(first,Kind::Fill,3,1);
      assert(venue.record(scope,events[1]) && venue.record(scope,events[2]));
      assert(other.try_receive(106,extra,&ref)==Receive::Accepted && extra==first && ref==original);
      assert(other.record(scope,events[1]) && other.record(scope,events[2]));
      assert(end.try_report(scope,events[1])==CounterDispatchV1::Applied);
      assert(end.try_report(scope,events[2])==CounterDispatchV1::Applied);
      filled=++tick;
      assert(venue.position_lots()==1 && venue.reserved_lots()==3 && !owner.delivered());
    });
    // A second hop inherits the original age budget. Starting a new budget
    // at dequeue would incorrectly admit this copy of the same decision.
    FencedCounterV1 delayed(scope,8,2,16);
    const auto cut=delayed.cut();
    assert(cut);
    const auto delayed_permit=delayed.activate(*cut,1,0,100);
    assert(delayed_permit && delayed.try_command(*delayed_permit,1,scope,first,timing,111)==
           CounterDispatchV1::Isolated);
    assert(end.revoke(*old));
    const auto next_cut=end.cut();
    assert(next_cut && next_cut->orders==1 && next_cut->facts==3 && next_cut->position==1);
    const auto next=end.activate(*next_cut,1,43,1,101);
    assert(next);
    reports_ready.release();
    assert(requests_ready.try_acquire_for(std::chrono::seconds(10)));

    // Handoff has enqueued both requests. Neither was recorded at the venue
    // until this thread dequeues it, and replays must enqueue no extra work.
    measured_stage("GTRADER_HOT_BEGIN:gateway_cancel_receive\n",
                   "GTRADER_HOT_END:gateway_cancel_receive\n",[&] {
      assert(venue.facts().size()==3 && !owner.delivered());
      assert(venue.try_receive(108,second,&original,&timing)==Receive::Accepted && original==100000000002ULL && second==events[3] && second.kind==Kind::Submit);
      assert(range.reference(second)==100000000065ULL);
      assert(directory->reference(second,0,entries[0])==100000000002ULL);
      assert(directory->lookup(3,7,100000000002ULL)==entries[0]);
      // An old sender claiming the new epoch must not consume this command.
      assert(end.try_command(*old,2,scope,second,original,ref,timing,109)==CounterDispatchV1::Fenced);
      assert(ref==0);
      assert(end.try_command(*next,2,scope,second,original,ref,timing,109)==CounterDispatchV1::Applied);
      assert(ref==100000000002ULL);
      second_received=++tick;
      assert(venue.try_receive(120,cancel,&original,&timing)==Receive::Accepted && original==100000000001ULL && cancel==events[4] && cancel.kind==Kind::CancelRequest &&
             cancel.plan==first.plan && cancel.cancel_request_id==91);
      assert(end.try_command(*old,2,scope,cancel,original,ref,timing,120)==CounterDispatchV1::Fenced);
      assert(ref==0);
      assert(end.try_command(*next,2,scope,cancel,original,ref,timing,120)==CounterDispatchV1::Applied);
      assert(ref==100000000001ULL);
      cancel_received=++tick;
      assert(other.try_receive(120,extra,&ref)==Receive::Accepted && extra==cancel && ref==original);
      assert(other.try_receive(121,extra,&ref)==Receive::Empty);
      assert(venue.try_receive(121,extra,&original)==Receive::Empty && !original && venue.facts().size()==5);
      events[5]=report(first,Kind::Cancelled,4,3,cancel.cancel_request_id);
      events[6]=report(first,Kind::Fill,5,1);
      assert(other.record(scope,events[5]) && other.record(scope,events[6]));
      events[7]=report(second,Kind::Accepted,6);
      events[8]=report(second,Kind::Fill,7,4);
      for (std::size_t i=5;i<events.size();++i) {
        assert(venue.record(scope,events[i]));
        assert(end.try_report(scope,events[i])==CounterDispatchV1::Applied);
        assert(end.try_report(scope,events[i])==CounterDispatchV1::Replay);
      }
      assert(venue.facts().size()==events.size() && !owner.delivered());
      for (std::size_t i=0;i<events.size();++i) assert(venue.facts()[i]==events[i]);
    });
    assert(end.revoke(*next));
    const auto closed=end.cut();
    assert(closed && closed->orders==2 && closed->facts==9 && closed->position==6 && !closed->reserved);
  });

  assert(reports_ready.try_acquire_for(std::chrono::seconds(10)));
  Fact refused{};
  unsigned second_handoff=0,cancel_handoff=0;
  measured_stage("GTRADER_HOT_BEGIN:memory_gateway\n",
                 "GTRADER_HOT_END:memory_gateway\n",[&] {
    assert(owner.try_report(scope,events[1])==Status::ReportApplied);
    assert(owner.try_report(scope,events[2])==Status::ReportApplied);
    assert(owner.position_lots()==1 && owner.reserved_lots()==3 && !owner.throttled());
    assert(owner.try_route(f.quote(2),106,events[3],{0,entries[0]})==Status::HandedOff &&
           events[3].plan.plan_id==87 && owner.throttled());
    assert(range.reference(events[3])==100000000065ULL);
    second_handoff=++tick;
    assert(owner.remaining_quote_capacity()==(bounded ? 0U : 63U));
    assert(owner.try_route(f.quote(3),107,refused,{1,entries[1]})==
           (bounded ? Status::QuoteCapacity : Status::Backpressure) && refused==Fact{});
    assert(owner.try_cancel(86,91,events[4])==Status::CancelRequested);
    cancel_handoff=++tick;
    assert(owner.try_cancel(86,91,refused)==Status::Replay && refused==Fact{});
    assert(owner.try_report(scope,events[2])==Status::Replay);
    assert(owner.pending()==5 && !owner.delivered() && owner.reserved_lots()==7);
    assert(uncertain.try_report(scope,events[1])==Status::ReportApplied);
    assert(uncertain.try_report(scope,events[2])==Status::ReportApplied);
    assert(uncertain.try_report(scope,events[2])==Status::Replay);
    assert(uncertain.position_lots()==1 && uncertain.reserved_lots()==3 && !uncertain.throttled());
    assert(uncertain.try_route(f.quote(2),106,refused,{0,entries[0]})==Status::ReconcileRequired &&
           refused==Fact{} && uncertain.first_anomaly()==events[2]);
    assert(uncertain.try_cancel(86,91,same)==Status::CancelRequested && same==events[4]);
  });
  requests_ready.release();
  gateway.join();
  for (std::size_t i=5;i<events.size();++i)
    assert(owner.try_report(scope,events[i])==Status::ReportApplied);
  assert(!owner.first_anomaly());
  assert(uncertain.try_report(scope,events[5])==Status::ReportApplied);
  assert(uncertain.try_report(scope,events[6])==Status::ReportApplied);
  assert(uncertain.try_report(scope,events[6])==Status::Replay);
  assert(uncertain.first_anomaly()==events[2] && uncertain.position_lots()==2 &&
         uncertain.reserved_lots()==2 && uncertain.protected_slots()==2 &&
         uncertain.pending()==6 && !uncertain.delivered() && uncertain.retire_gateway());
  // The owner still protects two cancelled lots against late reports.
  assert(owner.position_lots()==6 && owner.reserved_lots()==2 && owner.protected_slots()==2 &&
         owner.pending()==9 && !owner.delivered() && owner.throttled());

  const auto before_resume=++tick;
  pause.proceed.release();
  storage.join();
  const auto all_acked=++tick;
  assert(first_handoff<paused && paused<first_received && first_received<filled &&
         filled<second_handoff && second_handoff<cancel_handoff &&
         cancel_handoff<second_received && second_received<cancel_received &&
         cancel_received<before_resume && before_resume<first_ack && first_ack<all_acked);
  std::printf("gateway logical order: handoff1=%u paused=%u receive1=%u fill1=%u "
              "handoff2=%u cancel=%u receive2=%u receive_cancel=%u "
              "resume=%u ack1=%u ack9=%u\n",first_handoff,paused,first_received,filled,
              second_handoff,cancel_handoff,second_received,cancel_received,before_resume,
              first_ack,all_acked);
  assert(pause.syncs==9 && owner.delivered()==9 && !owner.pending() &&
         !owner.sidecar_failed() && !owner.throttled() && owner.healthy());
  assert(owner.retire_gateway());
  constexpr std::array orders{
      CounterOrderQueryV1{902,contracts::Side::Buy,100,4,2,0,CounterOrderStatusV1::Cancelled},
      CounterOrderQueryV1{903,contracts::Side::Buy,100,4,4,0,CounterOrderStatusV1::Filled}};
  assert(venue.fence_and_close({2,9,7,6,account},orders) && venue.position_lots()==6 &&
         venue.reserved_lots()==0);
}
} // namespace

int main() {
  verify_probe();
  char directory[]="/tmp/gtrader-reports-XXXXXX";
  assert(::mkdtemp(directory));
  drain_after_stall(std::filesystem::path(directory)/"reports.msf");
  // Keep one marked gateway window per trace. Ordinary runs cover both limits.
  if (!std::getenv("GTRADER_TRACE_HOT_PATH")) {
    zero_ack_generation(std::filesystem::path(directory)/"zero.msf");
    late_fill_moves_batch_resume_boundary(std::filesystem::path(directory)/"batch.msf");
    gateway_receives_before_first_sync(std::filesystem::path(directory)/"legacy.msf",false);
  }
  gateway_receives_before_first_sync(std::filesystem::path(directory)/"gateway.msf",true);
  std::filesystem::remove_all(directory);
}

#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <semaphore>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace gtrader::test {
extern thread_local bool count_owner_allocations,fail_next_allocation;
extern thread_local std::size_t owner_allocations;
}

namespace {
using namespace gtrader;
using namespace execution_projection;
using Receive=SimulatedCounterV1::Receive;
namespace fs=std::filesystem;
using Mode=MemorySidecarOpenModeV1;
using Kind=MemoryRouteKindV1;
constexpr MemoryScopeV1 scope{7,11,5,91,15,60,9,101,20261215,300,20,3,7};
constexpr ems::RoutePlanV1 plan{28,101,7,11,32,1,72,5,91,4,80,contracts::Side::Buy,321,15};
constexpr ems::RoutePlanV1 second{29,102,7,11,33,1,73,5,91,5,81,contracts::Side::Sell,333,15};
constexpr std::array events{
    MemoryRouteFactV1{1,Kind::Submit,plan,3,0,501,0,0,4,0},
    MemoryRouteFactV1{2,Kind::Accepted,plan,3,2,901},
    MemoryRouteFactV1{3,Kind::Fill,plan,3,3,902,771,0,1,320},
    MemoryRouteFactV1{4,Kind::CancelRequest,plan,3,0,203,0,203},
    MemoryRouteFactV1{5,Kind::Cancelled,plan,3,4,903,0,203,3},
    MemoryRouteFactV1{6,Kind::Submit,second,8,0,502,0,0,5,0},
    MemoryRouteFactV1{7,Kind::Rejected,second,8,5,904}};

void reopen_preserves_the_exact_ordered_prefix(const fs::path& path) {
  {
    MemorySidecarV1 writer(path,scope,Mode::CreateNew);
    assert(writer.healthy() && writer.facts().empty());
    for (std::size_t i=0;i<3;++i) assert(writer.append(events[i]));
  }
  {
    MemorySidecarV1 next(path,scope,Mode::RecoverExisting);
    assert(next.healthy() && next.facts().size()==3 &&
           std::ranges::equal(next.facts(),std::span(events).first(3)));
    for (const auto& fact:std::span(events).subspan(3)) assert(next.append(fact));
  }
  MemorySidecarV1 recovered(path,scope,Mode::RecoverExisting);
  assert(recovered.healthy() && std::ranges::equal(recovered.facts(),events));
}

void the_route_thread_never_touches_the_store(const fs::path& path) {
  {
    runtime::HotPathIoScopeV1 hot;
    MemorySidecarV1 denied(path,scope,Mode::CreateNew);
    assert(!denied.healthy() && !denied.append(events[0]));
  }
  assert(!fs::exists(path));
  MemorySidecarV1 writer(path,scope,Mode::CreateNew);
  assert(writer.append(events[0]));
  const auto before=fs::file_size(path);
  {
    runtime::HotPathIoScopeV1 hot;
    assert(!writer.healthy() && writer.facts().empty() && !writer.append(events[1]));
  }
  std::thread other([&] {
    assert(!writer.healthy() && writer.facts().empty() && !writer.append(events[1]));
    assert(!MemorySidecarV1(path,scope,Mode::RecoverExisting).healthy());
  });
  other.join();
  assert(fs::file_size(path)==before && writer.append(events[1]));
}

void wrong_scope_and_missing_or_malformed_events_cannot_advance(const fs::path& path) {
  {
    MemorySidecarV1 writer(path,scope,Mode::CreateNew);
    assert(writer.append(events[0]));
    const auto before=fs::file_size(path);
    for (auto invalid:{events[0],events[2],events[1]}) {
      if (invalid.delivery_sequence==2) ++invalid.plan.account_id;
      assert(!writer.append(invalid));
    }
    auto gap=events[1];
    ++gap.source_sequence;
    assert(!writer.append(gap));
    auto malformed=events[1];
    malformed.execution_id=34;
    assert(!writer.append(malformed));
    assert(fs::file_size(path)==before && writer.append(events[1]));
  }
  auto other=scope;
  ++other.epoch;
  assert(!MemorySidecarV1(path,other,Mode::RecoverExisting).healthy());
  other=scope;
  ++other.feed_epoch;
  assert(!MemorySidecarV1(path,other,Mode::RecoverExisting).healthy());
  assert(!MemorySidecarV1(path,scope,Mode::CreateNew).healthy());
  MemorySidecarV1 recovered(path,scope,Mode::RecoverExisting);
  assert(recovered.healthy() && recovered.facts().size()==2);
}

void only_the_same_real_trading_day_can_reopen(const fs::path& path) {
  auto other=scope;
  other.trading_day=20260229;
  assert(!MemorySidecarV1(path,other,Mode::CreateNew).healthy() && !fs::exists(path));
  other.trading_day=20240229;
  assert(MemorySidecarV1(path,other,Mode::CreateNew).healthy());
  assert(!MemorySidecarV1(path,scope,Mode::RecoverExisting).healthy());
}

using Step=MemorySidecarStepV1;
using Status=InMemoryExecutionStatusV1;
using Recovery=MemoryRecoveryV1;
using Fact=MemoryRouteFactV1;
constexpr MemoryScopeV1 session_scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};

constexpr std::array working_order{
    CounterOrderQueryV1{902,contracts::Side::Buy,100,4,0,4,CounterOrderStatusV1::Working}};

struct ProtectedFixture : test::MemoryFixture {
  auto session() const {
    return InMemoryExecutionV1(scope,8,stream,31,initial,orders,slots,16,strategy,reference,
                              MemoryProtectionV1{20241128}.as_storage_control());
  }
  Fact submit(InMemoryExecutionV1& owner,const fs::path& path) const {
    SimulatedCounterV1 empty(session_scope,8,2,16);
    MemorySidecarV1 cold(path,session_scope,Mode::CreateNew);
    assert(empty.fence_and_close({0,0,1,0,account}) && cold.restore_owner(owner,empty,99)==Recovery::Ready);
    Fact request{};
    assert(owner.try_route(quote(1),105,request)==Status::HandedOff &&
           cold.consume_one(owner)==Step::Unavailable && owner.pending()==1);
    return request;
  }
};

void a_retired_writer_closes_new_risk(const fs::path& path) {
  ProtectedFixture f;
  auto owner=f.session();
  SimulatedCounterV1 initial(session_scope,8,1,1);
  assert(initial.fence_and_close({0,0,1,0,account}));
  assert(owner.start_empty(initial,99)==Recovery::Ready);
  std::thread worker([&] {
    {
      MemorySidecarV1 first(path,session_scope,Mode::CreateNew);
      assert(first.consume_one(owner)==Step::Empty && !owner.sidecar_stopped());
    }
    assert(owner.sidecar_stopped() && !owner.sidecar_failed());
    MemorySidecarV1 replacement(path,session_scope,Mode::RecoverExisting);
    assert(replacement.healthy() && replacement.consume_one(owner)==Step::Unavailable);
  });
  worker.join();
  assert(owner.sidecar_stopped() && !owner.sidecar_failed() && owner.healthy());
  Fact out=events.front();
  assert(owner.try_route(f.quote(1),105,out)==Status::SidecarStopped && out==Fact{});
  assert(owner.remaining_quote_capacity()==f.strategy.max_sequence &&
         !owner.pending() && !owner.delivered() && !owner.protected_slots() &&
         owner.reserved_lots()==0 && owner.position_lots()==0 && !owner.order_progress(86));
}

void an_invalid_idle_writer_cannot_claim_the_only_consumer(const fs::path& directory) {
  ProtectedFixture f;
  for (const auto reason:{"missing","scope","ahead","replaced"}) {
    const auto path=directory/reason;
    auto owner=f.session();
    SimulatedCounterV1 initial(session_scope,8,1,1);
    assert(initial.fence_and_close({0,0,1,0,account}) &&
           owner.start_empty(initial,99)==Recovery::Ready);
    std::binary_semaphore probed{0},done{0};
    Step result{};
    std::thread stale([&] {
      const auto wrong=path.string()+".old";
      MemorySidecarV1 writer(wrong,path.filename()=="scope" ? scope : session_scope,
          path.filename()=="missing" ? Mode::RecoverExisting : Mode::CreateNew);
      if (path.filename()=="ahead") {
        auto source=f.session();
        auto recorded=f.submit(source,path.string()+".source");
        recorded.delivery_sequence=1;
        assert(writer.append(recorded));
      }
      if (path.filename()=="replaced") fs::rename(wrong,wrong+".displaced");
      result=writer.consume_one(owner);
      probed.release();
      done.acquire();  // Keep thread identities distinct.
    });
    assert(probed.try_acquire_for(std::chrono::seconds(5)));
    assert(!owner.pending() && !owner.delivered() && !owner.sidecar_failed());
    Fact request{};
    assert(owner.try_route(f.quote(1),105,request)==Status::HandedOff);
    std::thread current([&] {
      MemorySidecarV1 writer(path,session_scope,Mode::CreateNew);
      assert(writer.consume_one(owner)==Step::Stored && writer.facts().size()==1 &&
             writer.facts()[0].plan==request.plan && writer.consume_one(owner)==Step::Empty);
    });
    current.join();
    done.release();
    stale.join();
    assert(result==Step::Unavailable && owner.delivered()==1 && !owner.pending());
  }
}

void a_bound_writer_cannot_inject_another_prefix(const fs::path& path) {
  ProtectedFixture f;
  auto owner=f.session();
  SimulatedCounterV1 initial(session_scope,8,1,1);
  assert(initial.fence_and_close({0,0,1,0,account}) &&
         owner.start_empty(initial,99)==Recovery::Ready);
  std::array<Fact,2> expected{};
  std::binary_semaphore idle{0},published{0};
  std::thread consumer([&] {
    MemorySidecarV1 active(path,session_scope,Mode::CreateNew);
    const auto stale=path.string()+".other";
    MemorySidecarV1 other(stale,session_scope,Mode::CreateNew);
    assert(active.consume_one(owner)==Step::Empty);
    assert(other.healthy() && other.consume_batch(owner,32)==Step::Unavailable);
    fs::rename(stale,stale+".away");
    assert(!other.healthy() && !owner.sidecar_failed() && active.healthy());
    idle.release();
    assert(published.try_acquire_for(std::chrono::seconds(5)));
    // An idle binding already excludes direct appends and a fresh writer
    // with the same empty prefix, even on the very same consumer thread.
    assert(!active.append(expected[0]) && active.facts().empty());
    MemorySidecarV1 late(path.string()+".late",session_scope,Mode::CreateNew);
    assert(late.consume_one(owner)==Step::Unavailable && late.facts().empty());
    assert(!owner.delivered() && owner.pending()==2 && !owner.sidecar_failed());
    assert(active.consume_one(owner)==Step::Stored && owner.delivered()==1);
    auto conflict=expected[0];
    ++conflict.event_id;
    // The independent cold file can match the watermark but cannot
    // acknowledge a report against its conflicting request.
    assert(late.append(conflict) && late.consume_batch(owner,32)==Step::Unavailable);
    assert(late.facts().size()==1 && late.facts()[0]==conflict);
    assert(owner.delivered()==1 && owner.pending()==1 && !owner.sidecar_failed());
    assert(active.consume_batch(owner,32)==Step::Stored);
    assert(std::ranges::equal(active.facts(),expected));
  });
  assert(idle.try_acquire_for(std::chrono::seconds(5)));
  Fact request{};
  assert(owner.try_route(f.quote(1),105,request)==Status::HandedOff);
  const Fact accepted{0,Kind::Accepted,request.plan,1,2,702};
  assert(owner.try_report(session_scope,accepted)==Status::ReportApplied);
  expected={request,accepted};
  expected[0].delivery_sequence=1;
  expected[1].delivery_sequence=2;
  published.release();
  consumer.join();
  assert(!owner.sidecar_failed() && owner.delivered()==2 && !owner.pending());
}

void a_nonempty_first_binding_excludes_an_identical_writer(const fs::path& path) {
  ProtectedFixture f;
  auto owner=f.session();
  auto request=f.submit(owner,path);
  Fact accepted{0,Kind::Accepted,request.plan,1,2,702};
  assert(owner.try_report(session_scope,accepted)==Status::ReportApplied);
  request.delivery_sequence=1;
  accepted.delivery_sequence=2;
  std::thread consumer([&] {
    MemorySidecarV1 active(path,session_scope,Mode::RecoverExisting);
    assert(active.consume_batch(owner,1)==Step::Stored);
    const auto copy=path.string()+".copy";
    MemorySidecarV1 other(copy,session_scope,Mode::CreateNew);
    assert(other.append(request) && std::ranges::equal(active.facts(),other.facts()));
    assert(other.consume_one(owner)==Step::Unavailable && other.facts().size()==1);
    fs::rename(copy+".head",copy+".lost");
    assert(!other.healthy() && active.healthy() && !owner.sidecar_failed());
    assert(owner.delivered()==1 && owner.pending()==1);
    assert(active.consume_one(owner)==Step::Stored && active.consume_one(owner)==Step::Empty);
    assert(std::ranges::equal(active.facts(),std::array{request,accepted}));
  });
  consumer.join();
  assert(!owner.sidecar_failed() && owner.delivered()==2 && !owner.pending());
}

void a_stalled_sync_cannot_release_the_queue_head(const fs::path& path) {
  ProtectedFixture f;
  auto owner=f.session();
  const auto order=f.submit(owner,path);
  struct Pause {
    std::binary_semaphore entered{0},resume{0};
  } state;
  std::thread consumer([&] {
    MemorySidecarV1 writer(path,session_scope,Mode::RecoverExisting,{&state,nullptr,
        [](void* context,int fd) noexcept {
          auto& pause=*static_cast<Pause*>(context);
          pause.entered.release();
          pause.resume.acquire();
          return ::fsync(fd);
        }});
    {
      runtime::HotPathIoScopeV1 hot;
      assert(writer.consume_one(owner)==Step::Unavailable);
    }
    assert(writer.consume_one(owner)==Step::Stored &&
           writer.facts().size()==1 && writer.facts().front().plan==order.plan &&
           writer.consume_one(owner)==Step::Empty);
  });
  assert(state.entered.try_acquire_for(std::chrono::seconds(5)));
  assert(!owner.delivered() && owner.pending()==1 && !owner.sidecar_failed());
  state.resume.release();
  consumer.join();
  assert(owner.delivered()==1 && !owner.pending());
}

void a_batch_acknowledges_only_its_original_prefix(const fs::path& path) {
  ProtectedFixture f;
  auto owner=f.session();
  const auto submit=f.submit(owner,path);
  const Fact accepted{0,Kind::Accepted,submit.plan,1,2,702};
  const Fact fill{0,Kind::Fill,submit.plan,1,3,703,603,0,1,99};
  assert(owner.try_report(session_scope,accepted)==Status::ReportApplied);
  assert(owner.try_report(session_scope,fill)==Status::ReportApplied);
  struct Pause {
    std::binary_semaphore entered{0},resume{0};
    std::size_t writes{},syncs{};
    void stop() {
      entered.release();
      assert(resume.try_acquire_for(std::chrono::seconds(5)));
    }
  } state;
  std::thread consumer([&] {
    MemorySidecarV1 writer(path,session_scope,Mode::RecoverExisting,{&state,
        [](void* context,int fd,const std::uint8_t* bytes,std::size_t size) noexcept {
          auto& pause=*static_cast<Pause*>(context);
          if (!pause.writes++) pause.stop();
          return ::write(fd,bytes,size);
        },
        [](void* context,int fd) noexcept {
          auto& pause=*static_cast<Pause*>(context);
          if (!pause.syncs++) pause.stop();
          return ::fsync(fd);
        }});
    assert(writer.consume_batch(owner,0)==Step::Unavailable &&
           writer.consume_batch(owner,33)==Step::Unavailable);
    {
      runtime::HotPathIoScopeV1 hot;
      assert(writer.consume_batch(owner,32)==Step::Unavailable);
    }
    assert(writer.consume_batch(owner,32)==Step::Stored && state.syncs==1);
    assert(writer.facts().size()==3 && owner.delivered()==3 && owner.pending()==1);
    assert(writer.consume_batch(owner,1)==Step::Stored && state.syncs==2);
    assert(writer.consume_batch(owner,32)==Step::Empty && state.syncs==2);
  });
  // The witness alone cannot authorize any ACK. A new request published
  // while data I/O is paused belongs to the next batch.
  assert(state.entered.try_acquire_for(std::chrono::seconds(5)));
  assert(!owner.delivered() && owner.pending()==3 && !owner.sidecar_failed());
  Fact cancel{};
  assert(owner.try_cancel(submit.plan.plan_id,91,cancel)==Status::CancelRequested);
  state.resume.release();
  assert(state.entered.try_acquire_for(std::chrono::seconds(5)));
  assert(!owner.delivered() && owner.pending()==4 && !owner.sidecar_failed());
  state.resume.release();
  consumer.join();
  assert(owner.delivered()==4 && !owner.pending() && !owner.sidecar_failed());
  std::array expected{submit,accepted,fill,cancel};
  for (std::size_t i=0;i<expected.size();++i) expected[i].delivery_sequence=i+1;
  MemorySidecarV1 reopened(path,session_scope,Mode::RecoverExisting);
  assert(reopened.healthy() && std::ranges::equal(reopened.facts(),expected));
}

void an_uncertain_batch_preserves_the_previous_ack(const fs::path& dir) {
  ProtectedFixture f;
  for (const auto name:{"batch-missing","batch-torn","batch-sync"}) {
    const auto path=dir/name;
    auto owner=f.session();
    const auto submit=f.submit(owner,path);
    std::array expected{submit,Fact{0,Kind::Accepted,submit.plan,1,2,702},
        Fact{0,Kind::Fill,submit.plan,1,3,703,603,0,1,99},
        Fact{0,Kind::Fill,submit.plan,1,4,704,604,0,1,99}};
    for (const auto& report:std::span(expected).subspan(1))
      assert(owner.try_report(session_scope,report)==Status::ReportApplied);
    for (std::size_t i=0;i<expected.size();++i) expected[i].delivery_sequence=i+1;
    const bool sync_error=path.filename()=="batch-sync";
    std::thread consumer([&] {
      struct Fault {
        std::optional<std::size_t> remaining;
        bool fail_sync{};
      } fault;
      MemorySidecarV1 writer(path,session_scope,Mode::RecoverExisting,{&fault,
          [](void* context,int fd,const std::uint8_t* bytes,std::size_t size) noexcept -> ssize_t {
            auto& remaining=static_cast<Fault*>(context)->remaining;
            if (!remaining) return ::write(fd,bytes,size);
            if (!*remaining) { errno=EIO; return -1; }
            const auto written=::write(fd,bytes,std::min(size,*remaining));
            if (written>0) *remaining-=static_cast<std::size_t>(written);
            return written;
          },
          [](void* context,int fd) noexcept {
            if (static_cast<Fault*>(context)->fail_sync) { errno=EIO; return -1; }
            return ::fsync(fd);
          }});
      const auto header=fs::file_size(path);
      assert(writer.consume_one(owner)==Step::Stored && owner.delivered()==1);
      const auto prefix=fs::file_size(path);
      const auto frame=prefix-header;
      // Preserve one complete unacknowledged frame, optionally followed
      // by a single byte of the next frame, or fail sync after all three.
      const auto bytes=sync_error ? 3*frame : frame+(path.filename()=="batch-torn");
      if (sync_error) fault.fail_sync=true;
      else fault.remaining=bytes;
      assert(writer.consume_batch(owner,3)==Step::Failed && !writer.healthy());
      assert(owner.sidecar_failed() && owner.delivered()==1 && owner.pending()==3);
      assert(writer.consume_one(owner)!=Step::Stored && fs::file_size(path)==prefix+bytes);
    });
    consumer.join();
    Fact out{};
    assert(owner.try_route(f.quote(2),106,out)==Status::SidecarFault && out==Fact{});
    assert(owner.try_cancel(submit.plan.plan_id,91,out)==Status::CancelRequested);
    assert(owner.delivered()==1 && owner.pending()==4 && owner.sidecar_failed());
    const auto size=fs::file_size(path);
    MemorySidecarV1 reopened(path,session_scope,Mode::RecoverExisting);
    assert(reopened.healthy()==sync_error && fs::file_size(path)==size);
    if (sync_error) assert(std::ranges::equal(reopened.facts(),expected));
    else assert(reopened.facts().empty());
  }
}

void a_sync_hook_cannot_consume_the_same_head_twice(const fs::path& path) {
  ProtectedFixture f;
  auto owner=f.session();
  const auto request=f.submit(owner,path);
  assert(owner.try_report(session_scope,{0,Kind::Accepted,request.plan,1,2,702})==
         Status::ReportApplied);
  std::thread consumer([&] {
    struct Context {
      InMemoryExecutionV1& owner;
      MemorySidecarV1* writer{};
    } state{owner};
    MemorySidecarV1 writer(path,session_scope,Mode::RecoverExisting,{&state,nullptr,
        [](void* context,int fd) noexcept {
          const auto& c=*static_cast<Context*>(context);
          assert(c.writer->consume_one(c.owner)==Step::Unavailable);
          assert(!c.writer->healthy());
          assert(!c.owner.delivered() && c.owner.pending()==2 && !c.owner.sidecar_failed());
          return ::fsync(fd);
        }});
    state.writer=&writer;
    assert(writer.consume_batch(owner,2)==Step::Stored && writer.facts().size()==2);
  });
  consumer.join();
  assert(owner.delivered()==2 && !owner.pending() && !owner.sidecar_failed());
}

void sync_cannot_change_the_fact_that_was_encoded(const fs::path& path) {
  auto input=events.front();
  {
    MemorySidecarV1 writer(path,scope,Mode::CreateNew,{&input,nullptr,
        [](void* context,int fd) noexcept {
          ++static_cast<Fact*>(context)->event_id;
          return ::fsync(fd);
        }});
    assert(writer.append(input) && input!=events.front());
    assert(writer.facts().size()==1 && writer.facts().front()==events.front());
  }
  MemorySidecarV1 reopened(path,scope,Mode::RecoverExisting);
  assert(reopened.facts().size()==1 && reopened.facts().front()==events.front());
}

void a_changed_middle_frame_never_releases_the_batch(const fs::path& dir) {
  ProtectedFixture f;
  for (bool witness:{false,true}) {
    const auto path=dir/(witness?"middle-marker":"middle-row");
    auto owner=f.session();
    const auto order=f.submit(owner,path);
    assert(owner.try_report(session_scope,{0,Kind::Accepted,order.plan,1,2,702})==
           Status::ReportApplied);
    assert(owner.try_report(session_scope,{0,Kind::Fill,order.plan,1,3,703,603,0,1,99})==
           Status::ReportApplied);
    std::thread consumer([&] {
      struct Change { fs::path file; std::uintmax_t start{}; };
      Change change{witness ? fs::path(path.string()+".head") : path};
      change.start=fs::file_size(change.file);
      MemorySidecarV1 writer(path,session_scope,Mode::RecoverExisting,{&change,nullptr,
          [](void* context,int fd) noexcept {
            const auto& c=*static_cast<Change*>(context);
            const auto middle=static_cast<std::streamoff>((fs::file_size(c.file)+c.start)/2);
            std::fstream file(c.file,std::ios::binary|std::ios::in|std::ios::out);
            assert(file.seekg(middle));
            const auto byte=file.get();
            assert(byte!=EOF && file.seekp(middle).put(static_cast<char>(byte^1)));
            file.close();
            assert(file);
            return ::fsync(fd);
          }});
      assert(writer.consume_batch(owner,3)==Step::Failed && !writer.healthy());
    });
    consumer.join();
    assert(!owner.delivered() && owner.pending()==3 && owner.sidecar_failed());
    assert(!MemorySidecarV1(path,session_scope,Mode::RecoverExisting).healthy());
  }
}

void a_prior_record_changed_during_sync_blocks_the_next_ack(const fs::path& path) {
  ProtectedFixture f;
  auto owner=f.session();
  const auto order=f.submit(owner,path);
  assert(owner.try_report(session_scope,{0,Kind::Accepted,order.plan,1,2,702})==
         Status::ReportApplied);
  std::thread consumer([&] {
    struct Change { fs::path file; std::streamoff offset; unsigned syncs{}; };
    Change change{path,static_cast<std::streamoff>(fs::file_size(path))};
    MemorySidecarV1 writer(path,session_scope,Mode::RecoverExisting,{&change,nullptr,
        [](void* context,int fd) noexcept {
          auto& c=*static_cast<Change*>(context);
          if (++c.syncs==2) {
            std::fstream file(c.file,std::ios::binary|std::ios::in|std::ios::out);
            assert(file.seekg(c.offset));
            const int byte=file.get();
            assert(byte!=EOF && file.seekp(c.offset).put(static_cast<char>(byte^1)));
            file.close();
            assert(file);
            // Force a visible timestamp change even on coarse filesystems.
            fs::last_write_time(c.file,fs::last_write_time(c.file)-std::chrono::seconds(3));
          }
          return ::fsync(fd);
        }});
    assert(writer.consume_one(owner)==Step::Stored && owner.delivered()==1);
    assert(writer.consume_one(owner)==Step::Failed && !writer.healthy());
  });
  consumer.join();
  assert(owner.delivered()==1 && owner.pending()==1 && owner.sidecar_failed());
  assert(!MemorySidecarV1(path,session_scope,Mode::RecoverExisting).healthy());
}

// Only measure the consumer call. Startup replay and explicit history reads
// may allocate on this same thread.
Step without_new(auto consume) {
  assert(!test::count_owner_allocations);
  test::owner_allocations=0;
  test::count_owner_allocations=true;
  const auto result=consume();
  test::count_owner_allocations=false;
  assert(!test::owner_allocations);
  return result;
}

void single_and_batch_delivery_share_one_wrapping_queue(const fs::path& path) {
  ProtectedFixture f;
  auto owner=f.session();
  std::array<Fact,24> expected{};
  std::size_t count=0;
  std::uint64_t source=2;
  const auto publish=[&](std::uint64_t quote) {
    const auto start=count;
    auto& order=expected[count++];
    if (quote==1) order=f.submit(owner,path);
    else assert(owner.try_route(f.quote(quote),104+quote,order)==Status::HandedOff);
    for (int i=0;i<5;++i) {
      auto& report=expected[count++];
      report=i ? Fact{0,Kind::Fill,order.plan,quote,source,700+source,600+source,0,1,99}
               : Fact{0,Kind::Accepted,order.plan,quote,source,700+source};
      assert(owner.try_report(session_scope,report)==Status::ReportApplied);
      ++source;
    }
    for (std::size_t i=start;i<count;++i) expected[i].delivery_sequence=i+1;
  };
  publish(1);
  publish(2);
  std::binary_semaphore drained{0},ready{0};
  std::thread consumer([&] {
    MemorySidecarV1 writer(path,session_scope,Mode::RecoverExisting);
    assert(writer.consume_one(owner)==Step::Stored && owner.delivered()==1);
    const auto one=[&] { return without_new([&] { return writer.consume_one(owner); }); };
    const auto batch=[&](std::size_t limit) {
      return without_new([&] { return writer.consume_batch(owner,limit); });
    };
    assert(batch(9)==Step::Stored && owner.delivered()==10);
    assert(std::ranges::equal(writer.facts(),std::span(expected).first(10)));
    drained.release();
    assert(ready.try_acquire_for(std::chrono::seconds(5)));
    // The next eight records occupy physical slots 10..15 and 0..1.
    assert(batch(8)==Step::Stored && owner.delivered()==18);
    assert(one()==Step::Stored && owner.delivered()==19);
    assert(batch(32)==Step::Stored && owner.delivered()==24);
    assert(one()==Step::Empty && writer.facts().size()==24);
    assert(std::ranges::equal(writer.facts(),expected));
  });
  assert(drained.try_acquire_for(std::chrono::seconds(5)));
  assert(owner.pending()==2);
  publish(3);
  publish(4);
  assert(owner.pending()==14 && !owner.protected_slots());
  ready.release();
  consumer.join();
  assert(!owner.pending() && !owner.sidecar_failed() && owner.position_lots()==16);
  MemorySidecarV1 reopened(path,session_scope,Mode::RecoverExisting);
  assert(reopened.healthy() && std::ranges::equal(reopened.facts(),expected));
}

void a_failed_store_keeps_the_original_head(const fs::path& path) {
  ProtectedFixture f;
  auto owner=f.session();
  (void)f.submit(owner,path);
  std::thread consumer([&] {
    MemorySidecarV1 writer(path,session_scope,Mode::RecoverExisting,{nullptr,nullptr,
        [](void*,int) noexcept { errno=EIO; return -1; }});
    assert(writer.consume_one(owner)==Step::Failed && !writer.healthy());
    MemorySidecarV1 fresh(path.string()+".fresh",session_scope,Mode::CreateNew);
    assert(fresh.healthy() && fresh.consume_batch(owner,32)==Step::Failed && fresh.facts().empty());
  });
  consumer.join();
  Fact next{};
  assert(!owner.delivered() && owner.pending()==1 && owner.sidecar_failed() &&
         owner.try_route(f.quote(2),106,next)==Status::SidecarFault);
}

void missing_or_wrong_scope_cannot_downgrade_to_an_empty_prefix(const fs::path& path) {
  ProtectedFixture f;
  auto owner=f.session();
  SimulatedCounterV1 empty(session_scope,8,2,16);
  assert(empty.fence_and_close({0,0,1,0,account}));
  MemorySidecarV1 missing(path,session_scope,Mode::RecoverExisting);
  assert(missing.restore_owner(owner,empty,99)==Recovery::Unavailable);
  MemorySidecarV1 wrong(path.string()+".other",scope,Mode::CreateNew);
  assert(wrong.restore_owner(owner,empty,99)==Recovery::ScopeMismatch);
  MemorySidecarV1 fresh(path,session_scope,Mode::CreateNew);
  {
    runtime::HotPathIoScopeV1 hot;
    assert(fresh.restore_owner(owner,empty,99)==Recovery::Unavailable);
  }
  assert(fresh.restore_owner(owner,empty,99,2)==Recovery::Ready);
  Fact request{};
  assert(owner.try_route(f.quote(2),106,request)==Status::Unavailable &&
         owner.try_route(f.quote(3),107,request)==Status::HandedOff);
}

void the_first_delivery_checks_the_recovered_prefix(const fs::path& dir) {
  ProtectedFixture f;
  auto old=f.session();
  const auto order=f.submit(old,dir/"startup");
  const Fact accepted{0,Kind::Accepted,order.plan,1,2,702};
  auto saved=order;
  saved.delivery_sequence=1;
  for (const auto scenario:{"matching","conflict","watermark","scope"}) {
    const auto path=dir/scenario;
    auto owner=f.session();
    SimulatedCounterV1 counter(session_scope,8,2,16);
    assert(counter.record(session_scope,order) && counter.record(session_scope,accepted) &&
         counter.fence_and_close({1,2,2,0,account},working_order));
    {
      MemorySidecarV1 cold(path,session_scope,Mode::CreateNew);
      assert(cold.append(saved) && cold.restore_owner(owner,counter,105)==Recovery::Ready);
      assert(owner.delivered()==1 && owner.pending()==1);
    }
    const bool matching=path.filename()=="matching";
    std::thread consumer([&] {
      auto selected=path;
      auto identity=session_scope;
      if (!matching) {
        selected+=".other";
        if (path.filename()=="scope") ++identity.epoch;
        MemorySidecarV1 stale(selected,identity,Mode::CreateNew);
        auto prior=saved;
        if (path.filename()=="conflict") ++prior.event_id;
        if (path.filename()!="watermark") assert(stale.append(prior));
      }
      MemorySidecarV1 writer(selected,identity,Mode::RecoverExisting);
      const auto before=fs::file_size(selected);
      if (matching) {
        assert(writer.consume_one(owner)==Step::Stored && writer.facts().size()==2 &&
               writer.facts().back().event_id==accepted.event_id &&
               writer.consume_one(owner)==Step::Empty);
      } else {
        assert(writer.consume_one(owner)==Step::Failed && fs::file_size(selected)==before);
      }
    });
    consumer.join();
    assert(owner.delivered()==(matching ? 2U : 1U) && owner.pending()==(matching ? 0U : 1U) &&
           owner.sidecar_failed()!=matching);
  }
}

void a_bound_writer_continues_a_nonempty_recovered_prefix(const fs::path& path) {
  ProtectedFixture f;
  auto old=f.session(),owner=f.session();
  const auto order=f.submit(old,path);
  const Fact accepted{0,Kind::Accepted,order.plan,1,2,702};
  const Fact fill{0,Kind::Fill,order.plan,1,3,703,603,0,1,99};
  std::array expected{order,accepted,fill};
  for (std::size_t i=0;i<expected.size();++i) expected[i].delivery_sequence=i+1;
  SimulatedCounterV1 counter(session_scope,8,2,16);
  assert(counter.record(session_scope,order) && counter.record(session_scope,accepted) &&
         counter.fence_and_close({1,2,2,0,account},working_order));
  {
    MemorySidecarV1 cold(path,session_scope,Mode::RecoverExisting);
    assert(cold.append(expected[0]) && cold.restore_owner(owner,counter,105)==Recovery::Ready);
    assert(owner.delivered()==1 && owner.pending()==1);
  }
  assert(owner.try_report(session_scope,fill)==Status::ReportApplied);
  std::thread consumer([&] {
    MemorySidecarV1 writer(path,session_scope,Mode::RecoverExisting);
    assert(writer.consume_one(owner)==Step::Stored && owner.delivered()==2);
    assert(std::ranges::equal(writer.facts(),std::span(expected).first(2)));
    assert(without_new([&] { return writer.consume_one(owner); })==Step::Stored);
    assert(std::ranges::equal(writer.facts(),expected));
  });
  consumer.join();
  assert(owner.delivered()==3 && !owner.pending() && !owner.sidecar_failed());
  MemorySidecarV1 reopened(path,session_scope,Mode::RecoverExisting);
  assert(reopened.healthy() && std::ranges::equal(reopened.facts(),expected));
}

void failed_inspection_is_not_an_empty_history(const fs::path& path) {
  ProtectedFixture f;
  auto owner=f.session();
  auto order=f.submit(owner,path);
  order.delivery_sequence=1;
  std::thread consumer([&] {
    MemorySidecarV1 writer(path,session_scope,Mode::RecoverExisting);
    assert(writer.consume_one(owner)==Step::Stored && writer.healthy());
    test::fail_next_allocation=true;
    assert(writer.facts().empty() && !test::fail_next_allocation);
    assert(!writer.healthy() && writer.facts().empty() && writer.consume_one(owner)==Step::Failed);
  });
  consumer.join();
  Fact refused{};
  assert(owner.sidecar_failed() && owner.delivered()==1 && !owner.pending());
  assert(owner.try_route(f.quote(2),106,refused)==Status::SidecarFault && refused==Fact{});
  MemorySidecarV1 reopened(path,session_scope,Mode::RecoverExisting);
  assert(reopened.healthy() && reopened.facts().size()==1 && reopened.facts()[0]==order);
}

void a_running_owner_and_writer_cannot_be_swapped(const fs::path& path) {
  ProtectedFixture f;
  auto first=f.session(),second_owner=f.session();
  const auto order=f.submit(first,path);
  const Fact accepted{0,Kind::Accepted,order.plan,1,2,702};
  assert(first.try_report(session_scope,accepted)==Status::ReportApplied);
  SimulatedCounterV1 counter(session_scope,8,2,16);
  assert(counter.record(session_scope,order) && counter.record(session_scope,accepted) &&
         counter.fence_and_close({1,2,2,0,account},working_order));
  {
    MemorySidecarV1 cold(path.string()+".second",session_scope,Mode::CreateNew);
    auto saved=order;
    saved.delivery_sequence=1;
    assert(cold.append(saved) && cold.restore_owner(second_owner,counter,105)==Recovery::Ready);
    std::thread wrong([&] { assert(cold.consume_one(second_owner)==Step::Unavailable); });
    wrong.join();
  }
  std::thread consumer([&] {
    {
      MemorySidecarV1 writer(path,session_scope,Mode::RecoverExisting);
      assert(writer.consume_one(first)==Step::Stored);
      // The other owner has the same scope, prefix, and delivery watermark.
      assert(first.delivered()==second_owner.delivered() &&
             writer.consume_one(second_owner)==Step::Failed && writer.facts().size()==1);
    }
    MemorySidecarV1 reopened(path,session_scope,Mode::RecoverExisting);
    assert(reopened.consume_one(first)==Step::Failed && reopened.facts().size()==1);
  });
  consumer.join();
  assert(first.sidecar_failed() && second_owner.sidecar_failed() &&
         first.pending()==1 && second_owner.pending()==1);
}

void reusing_an_owner_address_does_not_reuse_a_writer(const fs::path& path,bool probe=false) {
  ProtectedFixture f;
  std::optional<InMemoryExecutionV1> slot;
  const auto reset=[&] {
    slot.emplace(f.scope,8,f.stream,31,f.initial,f.orders,f.slots,16,f.strategy,
                 f.reference,MemoryProtectionV1{20241128}.as_storage_control());
  };
  reset();
  auto order=f.submit(*slot,path);
  SimulatedCounterV1 counter(session_scope,8,2,16);
  const Fact accepted{0,Kind::Accepted,order.plan,1,2,702};
  assert(counter.record(session_scope,order) && counter.record(session_scope,accepted) &&
         counter.fence_and_close({1,2,2,0,account},working_order));
  std::binary_semaphore stored{0},replaced{0};
  std::thread consumer([&] {
    MemorySidecarV1 writer(path,session_scope,Mode::RecoverExisting);
    assert(writer.consume_one(*slot)==Step::Stored);
    stored.release();
    assert(replaced.try_acquire_for(std::chrono::seconds(5)));
    if (probe) {
      fs::rename(path,path.string()+".moved");
      assert(!writer.healthy() && !slot->sidecar_failed());
      return;
    }
    assert(writer.consume_one(*slot)==Step::Failed && writer.facts().size()==1);
  });
  assert(stored.try_acquire_for(std::chrono::seconds(5)));
  reset();
  MemorySidecarV1 cold(path.string()+".second",session_scope,Mode::CreateNew);
  order.delivery_sequence=1;
  assert(cold.append(order) && cold.restore_owner(*slot,counter,105)==Recovery::Ready);
  replaced.release();
  consumer.join();
  assert(slot->sidecar_failed()==!probe && slot->pending()==1 && slot->delivered()==1);
}

void a_forked_copy_cannot_use_the_inherited_writer(const fs::path& path) {
  MemorySidecarV1 writer(path,scope,Mode::CreateNew);
  assert(writer.append(events[0]));
  const auto child=::fork();
  assert(child>=0);
  if (!child) ::_exit(writer.append(events[1]) ? 1 : 0);
  int status{};
  assert(::waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
  assert(writer.append(events[1]));
}

void replaced_evidence_is_not_exposed(const fs::path& path) {
  MemorySidecarV1 writer(path,scope,Mode::CreateNew);
  assert(writer.append(events[0]));
  fs::rename(path,path.string()+".old");
  assert(fs::copy_file(path.string()+".old",path));
  assert(writer.facts().empty() && !writer.healthy() && !writer.append(events[1]));
}

void failed_sync_stops_without_ack_or_retry(const fs::path& path) {
  {
    MemorySidecarV1 writer(path,scope,Mode::CreateNew,{nullptr,nullptr,
        [](void*,int) noexcept { errno=EIO; return -1; }});
    assert(writer.healthy() && !writer.append(events[0]));
    const auto uncertain=fs::file_size(path);
    assert(!writer.healthy() && writer.facts().empty() &&
           !writer.append(events[0]) && fs::file_size(path)==uncertain);
  }
  MemorySidecarV1 recovered(path,scope,Mode::RecoverExisting);
  assert(recovered.healthy() && recovered.facts().size()==1 &&
         recovered.facts()[0]==events[0] && !recovered.append(events[0]) &&
         recovered.append(events[1]));
}

void damaged_history_is_never_repaired_by_discarding_a_tail(const fs::path& dir) {
  for (const auto damage:{"whole-frame","torn-frame","corrupt","new-inode","lost-head","missing-witness"}) {
    const auto path=dir/damage;
    const auto head=path.string()+".head";
    std::uintmax_t prefix{},witness{};
    {
      MemorySidecarV1 writer(path,scope,Mode::CreateNew);
      assert(writer.append(events[0]));
      prefix=fs::file_size(path);
      witness=fs::file_size(head);
      assert(writer.append(events[1]));
    }
    if (path.filename()=="whole-frame") fs::resize_file(path,prefix);
    else if (path.filename()=="torn-frame") fs::resize_file(path,fs::file_size(path)-1);
    else if (path.filename()=="corrupt") {
      std::fstream file(path,std::ios::binary|std::ios::in|std::ios::out);
      file.seekg(static_cast<std::streamoff>(prefix)-12);
      const auto byte=file.get();
      assert(byte!=EOF && file.seekp(static_cast<std::streamoff>(prefix)-12).put(
          static_cast<char>(byte^1)));
    } else if (path.filename()=="new-inode") {
      fs::rename(path,dir/"prior");
      assert(fs::copy_file(dir/"prior",path));
    } else if (path.filename()=="missing-witness") fs::resize_file(head,witness);
    else assert(fs::remove(head));
    const auto size=fs::file_size(path);
    MemorySidecarV1 failed(path,scope,Mode::RecoverExisting);
    assert(!failed.healthy() && failed.facts().empty() &&
           !failed.append(events[2]) && fs::file_size(path)==size);
  }
}

void a_different_pair_for_the_same_scope_cannot_replace_the_original(const fs::path& path) {
  const auto other=path.string()+".other";
  assert(MemorySidecarV1(path,scope,Mode::CreateNew).append(events[0]));
  assert(MemorySidecarV1(other,scope,Mode::CreateNew).healthy());
  fs::rename(other,path);
  fs::rename(other+".head",path.string()+".head");
  assert(!MemorySidecarV1(path,scope,Mode::RecoverExisting).healthy());
}

void replacing_the_name_during_sync_cannot_ack(const fs::path& path) {
  auto active=path;
  MemorySidecarV1 writer(path,scope,Mode::CreateNew,{&active,nullptr,
      [](void* context,int fd) noexcept {
        const auto& path=*static_cast<fs::path*>(context);
        fs::rename(path,path.string()+".moved");
        assert(fs::copy_file(path.string()+".moved",path));
        return ::fsync(fd);
      }});
  assert(writer.healthy() && !writer.append(events[0]) &&
         !writer.healthy() && writer.facts().empty());
}
void idle_failure_blocks_the_first_submit(const fs::path& path) {
  ProtectedFixture f;
  auto owner=f.session();
  SimulatedCounterV1 initial(session_scope,8,1,1);
  assert(initial.fence_and_close({0,0,1,0,account}) &&
         owner.start_empty(initial,99)==Recovery::Ready);
  std::thread consumer([&] {
    MemorySidecarV1 writer(path,session_scope,Mode::CreateNew);
    assert(writer.consume_one(owner)==Step::Empty);
    {
      runtime::HotPathIoScopeV1 hot;
      assert(!writer.healthy() && !owner.sidecar_failed());
    }
    std::thread other([&] { assert(!writer.healthy()); });
    other.join();
    assert(writer.healthy() && !owner.sidecar_failed());
    fs::rename(path,path.string()+".away");
    assert(!writer.healthy() && owner.sidecar_failed());
    fs::rename(path.string()+".away",path);
    assert(writer.consume_one(owner)==Step::Failed && !writer.healthy());
    MemorySidecarV1 fresh(path.string()+".fresh",session_scope,Mode::CreateNew);
    assert(fresh.consume_one(owner)==Step::Failed);
  });
  consumer.join();
  Fact out{};
  assert(owner.try_route(f.quote(1),105,out)==Status::SidecarFault && out==Fact{});
  assert(!owner.delivered() && !owner.pending() && !owner.protected_slots());
}

void a_closed_sidecar_preserves_gateway_protection(const fs::path& path,
                                                  Status rejection,bool drained) {
  ProtectedFixture f;
  auto owner=f.session();
  SimulatedCounterV1 initial(session_scope,8,1,1),venue(session_scope,8,64,512);
  assert(initial.fence_and_close({0,0,1,0,account}));
  assert(owner.start_empty(initial,99)==Recovery::Ready);
  const auto permit=owner.bind_gateway(venue);
  assert(permit);
  const bool stopped=rejection==Status::SidecarStopped;
  const bool bind_before_submit=stopped && !drained;
  std::binary_semaphore bound{0},submitted{0};
  std::thread consumer([&] {
    if (bind_before_submit) {
      // Retire the idle binding with a live request still awaiting its first ACK.
      {
        MemorySidecarV1 writer(path,session_scope,Mode::CreateNew);
        assert(writer.consume_one(owner)==Step::Empty);
        bound.release();
        assert(submitted.try_acquire_for(std::chrono::seconds(5)));
        assert(writer.healthy() && !owner.sidecar_stopped() && owner.pending()==1);
      }
      MemorySidecarV1 replacement(path,session_scope,Mode::RecoverExisting);
      assert(replacement.healthy() && replacement.consume_one(owner)==Step::Unavailable);
      return;
    }
    assert(submitted.try_acquire_for(std::chrono::seconds(5)));
    if (drained) {
      MemorySidecarV1 writer(path,session_scope,Mode::CreateNew);
      assert(writer.consume_one(owner)==Step::Stored && writer.consume_one(owner)==Step::Empty);
      if (stopped) return;
      const auto head=path.string()+".head";
      fs::rename(head,head+".away");
      assert(writer.facts().empty() && owner.sidecar_failed());
      fs::rename(head+".away",head);
      assert(writer.consume_batch(owner,32)==Step::Failed && writer.consume_one(owner)==Step::Failed);
      return;
    }
    MemorySidecarV1 writer(path,session_scope,Mode::CreateNew,{nullptr,nullptr,
        [](void*,int) noexcept { errno=EIO; return -1; }});
    assert(writer.consume_one(owner)==Step::Failed && !writer.healthy());
  });
  if (bind_before_submit) assert(bound.try_acquire_for(std::chrono::seconds(5)));
  Fact first{},cancel{};
  assert(owner.try_route(f.quote(1),105,first)==Status::HandedOff);
  submitted.release();
  consumer.join();
  const unsigned delivered=drained ? 1 : 0;
  assert(owner.sidecar_failed()!=stopped && owner.sidecar_stopped()==stopped);
  Fact next=first;
  assert(owner.try_route(f.quote(2),106,next)==rejection && next==Fact{});
  assert(owner.delivered()==delivered && owner.pending()==1-delivered &&
         owner.remaining_quote_capacity()==f.strategy.max_sequence-1 &&
         owner.reserved_lots()==4 && owner.protected_slots()==7 && !owner.order_progress(87));
  assert(owner.try_cancel(86,91,cancel)==Status::CancelRequested);
  assert(owner.try_cancel(86,91,next)==Status::Replay && next==Fact{});
  Fact cancelled{0,Kind::Cancelled,first.plan,1,2,702,0,91,4};
  Fact late{0,Kind::Fill,first.plan,1,3,703,603,0,1,99};
  std::thread receiver([&] {
    assert(venue.bind_receiver(permit));
    Fact item{};
    assert(venue.try_receive(106,item)==Receive::Accepted && item==first);
    assert(venue.try_receive(107,item)==Receive::Accepted && item==cancel);
    assert(venue.try_receive(108,item)==Receive::Empty && item==Fact{});
    assert(venue.record(session_scope,cancelled) && venue.record(session_scope,late));
  });
  receiver.join();
  assert(owner.try_report(session_scope,cancelled)==Status::ReportApplied);
  assert(owner.try_report(session_scope,late)==Status::ReportApplied);
  assert(owner.try_report(session_scope,cancelled)==Status::Replay);
  assert(owner.try_report(session_scope,late)==Status::Replay);
  assert(owner.try_route(f.quote(2),108,next)==rejection && next==Fact{});
  assert(owner.reserved_lots()==3 && owner.position_lots()==1 && owner.protected_slots()==3 &&
         owner.pending()==4-delivered && owner.delivered()==delivered &&
         owner.remaining_quote_capacity()==f.strategy.max_sequence-1);
  assert(owner.sidecar_failed()!=stopped && owner.sidecar_stopped()==stopped &&
         owner.healthy() && !owner.first_anomaly() && owner.retire_gateway());
}
} // namespace

int main() {
  char name[]="/tmp/gtrader-sidecar-XXXXXX";
  assert(::mkdtemp(name));
  const fs::path dir(name);
  reopen_preserves_the_exact_ordered_prefix(dir/"facts");
  the_route_thread_never_touches_the_store(dir/"owner");
  wrong_scope_and_missing_or_malformed_events_cannot_advance(dir/"scope");
  failed_sync_stops_without_ack_or_retry(dir/"sync");
  damaged_history_is_never_repaired_by_discarding_a_tail(dir);
  replacing_the_name_during_sync_cannot_ack(dir/"rename");
  only_the_same_real_trading_day_can_reopen(dir/"day");
  assert(fs::create_directory(dir/"idle"));
  an_invalid_idle_writer_cannot_claim_the_only_consumer(dir/"idle");
  a_retired_writer_closes_new_risk(dir/"retired");
  a_bound_writer_cannot_inject_another_prefix(dir/"bound");
  a_nonempty_first_binding_excludes_an_identical_writer(dir/"bound-pending");
  a_stalled_sync_cannot_release_the_queue_head(dir/"blocked");
  a_batch_acknowledges_only_its_original_prefix(dir/"batch-paused");
  an_uncertain_batch_preserves_the_previous_ack(dir);
  a_sync_hook_cannot_consume_the_same_head_twice(dir/"recursive");
  sync_cannot_change_the_fact_that_was_encoded(dir/"input-snapshot");
  a_changed_middle_frame_never_releases_the_batch(dir);
  a_prior_record_changed_during_sync_blocks_the_next_ack(dir/"prior-change");
  single_and_batch_delivery_share_one_wrapping_queue(dir/"batch-wrap");
  a_different_pair_for_the_same_scope_cannot_replace_the_original(dir/"replaced");
  a_forked_copy_cannot_use_the_inherited_writer(dir/"fork");
  replaced_evidence_is_not_exposed(dir/"stale");
  a_failed_store_keeps_the_original_head(dir/"failed-head");
  a_closed_sidecar_preserves_gateway_protection(dir/"failed-venue",Status::SidecarFault,false);
  a_closed_sidecar_preserves_gateway_protection(dir/"drained-venue",Status::SidecarFault,true);
  a_closed_sidecar_preserves_gateway_protection(dir/"stopped-pending",Status::SidecarStopped,false);
  a_closed_sidecar_preserves_gateway_protection(dir/"stopped-drained",Status::SidecarStopped,true);
  idle_failure_blocks_the_first_submit(dir/"idle-venue");
  missing_or_wrong_scope_cannot_downgrade_to_an_empty_prefix(dir/"empty");
  assert(fs::create_directory(dir/"binding"));
  the_first_delivery_checks_the_recovered_prefix(dir/"binding");
  a_bound_writer_continues_a_nonempty_recovered_prefix(dir/"resumed");
  failed_inspection_is_not_an_empty_history(dir/"inspection");
  a_running_owner_and_writer_cannot_be_swapped(dir/"switch");
  reusing_an_owner_address_does_not_reuse_a_writer(dir/"reuse");
  reusing_an_owner_address_does_not_reuse_a_writer(dir/"reuse-probe",true);
  fs::remove_all(dir);
}

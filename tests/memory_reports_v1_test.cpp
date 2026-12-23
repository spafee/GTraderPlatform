#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/simulated_counter_v1.hpp>
#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <semaphore>
#include <thread>
#include <unistd.h>

using namespace gtrader;
using namespace execution_projection;
using Status=InMemoryExecutionStatusV1;
using Recovery=MemoryRecoveryV1;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using Mode=MemorySidecarOpenModeV1;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
namespace {
using Query=CounterOrderQueryV1;
using State=CounterOrderStatusV1;
constexpr auto buy=contracts::Side::Buy;
constexpr Query open_first{902,buy,100,4,0,4,State::Working};
constexpr Query open_second{903,buy,100,4,0,4,State::Working};
constexpr Query partial_first{902,buy,100,4,1,3,State::Working};
constexpr Query rejected_first{902,buy,100,4,0,0,State::Rejected};
constexpr Query closed_first{902,buy,100,4,3,0,State::Cancelled};
using Owner=InMemoryExecutionV1;
struct Fixture : test::MemoryFixture {
  auto session(std::size_t capacity=16,std::size_t high=0,std::size_t low=0) const {
    return Owner(this->scope,8,stream,31,initial,orders,slots,capacity,strategy,reference,
                 MemoryProtectionV1{20241128,high,low}.as_storage_control());
  }
  void start(Owner& o) const {
    SimulatedCounterV1 initial_counter(::scope,8,2,16);
    assert(initial_counter.fence_and_close({0,0,1,0,account}));
    assert(o.start_empty(initial_counter,99)==Recovery::Ready);
  }
};
Fact report(const Fact& order,Kind kind,std::uint64_t sequence,
            std::uint64_t lots=0,std::uint64_t cancel=0) {
  return {0,kind,order.plan,order.quote_sequence,sequence,700+sequence,
          kind==Kind::Fill ? 600+sequence : 0,cancel,lots,kind==Kind::Fill ? 99 : 0};
}
struct Storage {
  char path[48]{"/tmp/gt335-reports-XXXXXX"};
  std::filesystem::path file;
  Storage() {
    assert(::mkdtemp(path));
    file=std::filesystem::path(path)/"facts";
  }
  ~Storage() { std::filesystem::remove_all(path); }
};
using Step=MemorySidecarStepV1;
using Counter=SimulatedCounterV1;
void persist(Owner& o,const Storage& storage,Mode mode,std::size_t count) {
  std::thread consumer([&] {
    MemorySidecarV1 writer(storage.file,scope,mode);
    for (std::size_t i=0;i<count;++i) assert(writer.consume_one(o)==Step::Stored);
    if (!o.pending()) assert(writer.consume_one(o)==Step::Empty);
  });
  consumer.join();
}
void protected_capacity_beats_new_risk() {
  Fixture f;
  auto o=f.session(8);
  Fact first{},unused{},cancel{};
  assert(o.try_route(f.quote(1),105,unused)==Status::ReconcileRequired);
  f.start(o);
  assert(!o.bind_consumer() && !o.front() && !o.discard_front());
  assert(o.try_route(f.quote(1),105,first)==Status::HandedOff);
  assert(first.plan.plan_id==86 && first.lots==4 && !first.delivery_sequence);
  assert(o.reserved_lots()==4 && o.position_lots()==0 && o.protected_slots()==7);
  assert(o.try_route(f.quote(2),106,unused)==Status::Backpressure && !unused.plan.plan_id);
  assert(o.try_route(f.quote(1),120,unused)==Status::Replay && !unused.plan.plan_id);
  assert(o.try_report(scope,report(first,Kind::Accepted,2))==Status::ReportApplied);
  assert(o.try_report(scope,report(first,Kind::Fill,3,1))==Status::ReportApplied);
  assert(o.try_report(scope,report(first,Kind::Fill,3,1))==Status::Replay);
  assert(o.try_cancel(86,91,cancel)==Status::CancelRequested && cancel.cancel_request_id==91);
  assert(o.try_cancel(86,91,unused)==Status::Replay && !unused.plan.plan_id);
  assert(o.try_report(scope,report(first,Kind::Cancelled,4,3,91))==Status::ReportApplied);
  assert(o.position_lots()==1 && o.reserved_lots()==3 && o.protected_slots()==3);
  for (std::uint64_t i=5;i<=7;++i)
    assert(o.try_report(scope,report(first,Kind::Fill,i,1))==Status::ReportApplied);
  assert(o.position_lots()==4 && o.reserved_lots()==0 && !o.protected_slots() &&
         o.pending()==8 && o.completed_commands()==1);
  Storage storage;
  // Releasing credits permits new risk only while the writer is live.
  std::binary_semaphore drained{0},submitted{0};
  std::thread consumer([&] {
    MemorySidecarV1 writer(storage.file,scope,Mode::CreateNew);
    for (int i=0;i<8;++i) assert(writer.consume_one(o)==Step::Stored);
    assert(writer.consume_one(o)==Step::Empty);
    drained.release();
    assert(submitted.try_acquire_for(std::chrono::seconds(5)));
    assert(writer.consume_one(o)==Step::Stored);
  });
  assert(drained.try_acquire_for(std::chrono::seconds(5)));
  assert(o.delivered()==8 && !o.pending() && !o.sidecar_stopped());
  assert(o.try_route(f.quote(2),109,unused)==Status::HandedOff && unused.plan.plan_id==87);
  submitted.release();
  consumer.join();
  assert(o.delivered()==9 && !o.pending() && o.sidecar_stopped());
}
void faults_block_risk_without_discarding_evidence() {
  Fixture f;
  auto o=f.session(24);
  f.start(o);
  Fact first{},second{},cancel{};
  assert(o.try_route(f.quote(1),105,first)==Status::HandedOff);
  Storage storage;
  std::thread consumer([&] {
    const auto fail=[](void*,int) noexcept { errno=EIO; return -1; };
    MemorySidecarV1 writer(storage.file,scope,Mode::CreateNew,{nullptr,nullptr,fail});
    assert(writer.healthy());
    assert(writer.consume_one(o)==Step::Failed && !writer.healthy());
  });
  consumer.join();
  assert(o.sidecar_failed() && !o.delivered() && o.pending()==1);
  assert(o.try_route(f.quote(2),106,second)==Status::SidecarFault);
  assert(o.try_cancel(86,91,cancel)==Status::CancelRequested);
  assert(o.try_report(scope,report(first,Kind::Fill,2,2))==Status::ReportApplied);
  assert(o.try_report(scope,report(first,Kind::Cancelled,3,2,91))==Status::ReportApplied);
  assert(o.pending()==4 && !o.delivered() && o.reserved_lots()==2);
  auto wrong=scope;
  ++wrong.epoch;
  assert(o.try_report(wrong,report(first,Kind::Fill,4,1))==Status::ReconcileRequired);
  assert(o.pending()==4 && o.reserved_lots()==2 && o.position_lots()==2);
  assert(o.try_report(scope,report(first,Kind::Fill,4,1))==Status::ReportApplied);
  assert(o.position_lots()==3 && o.reserved_lots()==1 && o.pending()==5);
}
void missing_or_conflicting_reports_isolate_new_risk() {
  for (int fault=0;fault<7;++fault) {
    Fixture f;
    auto o=f.session(24);
    f.start(o);
    Fact first{},second{};
    assert(o.try_route(f.quote(1),105,first)==Status::HandedOff);
    assert(o.try_report(scope,report(first,Kind::Fill,2,1))==Status::ReportApplied);
    auto bad=report(first,Kind::Fill,3,1);
    switch (fault) {
      case 0: bad.source_sequence=UINT64_MAX; break;
      case 1: ++bad.plan.expected_venue_session_id; break;
      case 2: bad.price_ticks=101; break;
      case 3: bad.lots=4; break;
      case 4: --bad.execution_id; break;
      case 5: --bad.event_id; break;
      case 6: bad=report(first,Kind::Fill,2,2); break;
    }
    assert(o.try_report(scope,bad)==Status::ReconcileRequired && o.first_anomaly()==bad);
    assert(o.try_route(f.quote(2),106,second)==Status::ReconcileRequired);
    assert(o.position_lots()==1 && o.pending()==2 && o.reserved_lots()==3);
    assert(o.try_report(scope,report(first,Kind::Fill,3,3))==Status::ReportApplied);
    assert(o.position_lots()==4 && o.pending()==3 && o.reserved_lots()==0);
    assert(o.try_route(f.quote(2),106,second)==Status::ReconcileRequired);
  }
}
void invalid_order_binding_is_rejected_before_any_route() {
  Fixture reordered;
  std::swap(reordered.slots.front(),reordered.slots.back());
  assert(reordered.session().healthy());
  for (int i=0;i<6;++i) {
    Fixture f;
    if (i==0) ++f.slots[1].order_revision;
    if (i==1) ++f.orders[1].venue;
    if (i==2) f.orders[1].side=contracts::Side::Sell;
    if (i==3) f.slots[1].order_id=7000;
    if (i==4) f.slots.back().order_id=f.slots.front().order_id;
    if (i==5) f.slots.back().reservation_id=f.slots.front().reservation_id;
    auto owner=f.session();
    assert(!owner.healthy());
  }
}
void bad_quote_preserves_existing_orders() {
  for (auto fault:{0,1,2}) {
    Fixture f;
    auto o=f.session();
    f.start(o);
    Fact first{},output{};
    assert(o.try_route(f.quote(1),105,first)==Status::HandedOff);
    auto invalid=f.quote(fault==0 ? 3 : (fault==1 ? 2 : 1));
    if (fault==2) ++invalid.bid_lots;
    const auto status=o.try_route(invalid,fault==1 ? 160 : 106,output);
    assert(status!=Status::HandedOff && !output.plan.plan_id);
    assert(o.try_report(scope,report(first,Kind::Fill,2,1))==Status::ReportApplied);
    assert(o.try_cancel(86,91,output)==Status::CancelRequested);
    assert(o.try_route(f.quote(2),106,output)==Status::ReconcileRequired);
  }
}
void recover_entire_account_even_if_local_tail_is_absent() {
  for (std::size_t prefix:{0,1,4,6,8}) {
    Fixture f;
    Storage storage;
    Counter counter(scope,8,64,512);
    Fact first{},second{},request{};
    {
      auto old=f.session();
      f.start(old);
      auto receive=[&](Fact fact){
        assert(counter.record(scope,fact) && old.try_report(scope,fact)==Status::ReportApplied);
      };
      assert(old.try_route(f.quote(1),105,first)==Status::HandedOff);
      assert(counter.record(scope,first) && !counter.fence_and_close({1,1,1,0,account},std::array{open_first}));
      receive(report(first,Kind::Accepted,2));
      receive(report(first,Kind::Fill,3,1));
      assert(old.try_cancel(86,91,request)==Status::CancelRequested);
      assert(counter.record(scope,request) && !counter.fence_and_close({1,4,3,1,account},std::array{partial_first}));
      receive(report(first,Kind::Cancelled,4,3,91));
      receive(report(first,Kind::Fill,5,2));
      assert(old.try_route(f.quote(2),106,second)==Status::HandedOff);
      assert(counter.record(scope,second) && !counter.fence_and_close({2,7,5,3,account},std::array{closed_first,open_second}));
      receive(report(second,Kind::Accepted,6));
      assert(old.reserved_lots()==5 && old.position_lots()==3);
      persist(old,storage,Mode::CreateNew,prefix);
      assert(old.pending()==8-prefix);
    }
    auto next=f.session(24);
    {
      MemorySidecarV1 cold(storage.file,scope,Mode::RecoverExisting);
      assert(cold.healthy() && cold.facts().size()==prefix);
      assert(next.start_empty(counter,102)==Recovery::Incomplete);
      assert(cold.restore_owner(next,counter,102)==Recovery::Incomplete);
      assert(counter.fence_and_close({2,8,6,3,account},std::array{open_second,closed_first}) && !counter.record(scope,second));
      assert(next.start_empty(counter,102)==Recovery::Incomplete);
      auto tiny=f.session(8);
      if (8-prefix+6>8) {
        assert(cold.restore_owner(tiny,counter,102)==Recovery::Capacity);
        assert(!tiny.position_lots() && !tiny.pending() && !tiny.protected_slots());
      }
      assert(cold.restore_owner(next,counter,102)==Recovery::Ready);
      auto duplicate=f.session(24);
      assert(cold.restore_owner(duplicate,counter,102)==Recovery::Claimed);
      assert(!duplicate.reserved_lots() && !duplicate.pending() && !duplicate.delivered());
      assert(duplicate.try_route(f.quote(3),107,request)!=Status::HandedOff);
    }
    // The late window on the first route is closed. The second is still working.
    assert(next.reserved_lots()==4 && next.position_lots()==3);
    assert(next.protected_slots()==6 && next.delivered()==prefix && next.pending()==8-prefix);
    assert(next.try_report(scope,report(first,Kind::Fill,5,2))==Status::Replay);
    assert(next.try_route(f.quote(1),107,request)==Status::Unavailable && !request.plan.plan_id);
    assert(next.try_route(f.quote(2),107,request)==Status::Unavailable && !request.plan.plan_id);
    auto stale=f.quote(3);
    stale.receive_time_ns=102;
    assert(next.try_route(stale,107,request)==Status::Unavailable && !request.plan.plan_id);
    assert(next.try_route(f.quote(3),107,request)==Status::HandedOff);
    assert(request.plan.plan_id==88 && request.plan.intent_id==102);
    assert(next.try_report(scope,report(first,Kind::Fill,7,1))==Status::ReconcileRequired);
    assert(next.reserved_lots()==8 && next.position_lots()==3);
    assert(next.try_report(scope,report(second,Kind::Fill,7,4))==Status::ReportApplied);
    assert(next.position_lots()==7 && next.reserved_lots()==4);
    persist(next,storage,Mode::RecoverExisting,10-prefix);
    assert(!next.pending() && next.delivered()==10);
    MemorySidecarV1 verify(storage.file,scope,Mode::RecoverExisting);
    assert(verify.healthy() && verify.facts().size()==10);
    for (std::size_t i=0;i<counter.facts().size();++i) {
      auto expected=counter.facts()[i];
      expected.delivery_sequence=i+1;
      assert(verify.facts()[i]==expected);
    }
  }
}

void no_signal_tail_does_not_replay_old_decisions() {
  Fixture f;
  Storage storage;
  Counter counter(scope,8,64,512);
  Fact request{},out{};
  {
    auto old=f.session();
    f.start(old);
    assert(old.try_route(f.quote(1),105,request)==Status::HandedOff && counter.record(scope,request));
    auto rejection=report(request,Kind::Rejected,2);
    assert(counter.record(scope,rejection) && old.try_report(scope,rejection)==Status::ReportApplied);
    assert(old.reserved_lots()==4);
    auto no_signal=f.quote(2);
    no_signal.ask_ticks=105;
    assert(old.try_route(no_signal,106,out)==Status::NoSignal);
  }
  assert(counter.fence_and_close({1,2,2,0,account},std::array{rejected_first}));
  MemorySidecarV1 cold(storage.file,scope,Mode::CreateNew);
  auto next=f.session();
  assert(cold.restore_owner(next,counter,102,2)==Recovery::Ready);
  assert(next.reserved_lots()==0 && next.position_lots()==0);
  assert(next.try_route(f.quote(2),107,out)==Status::Unavailable);
  assert(next.try_route(f.quote(3),107,out)==Status::HandedOff && out.plan.plan_id==88);
}

void incomplete_or_incompatible_evidence_stays_closed() {
  Fixture f;
  Storage storage;
  Counter counter(scope,8,64,512);
  Fact submit{},out{};
  {
    auto old=f.session();
    f.start(old);
    assert(old.try_route(f.quote(1),105,submit)==Status::HandedOff);
    auto wrong=scope;
    ++wrong.epoch;
    assert(counter.record(scope,submit));
    assert(!counter.record(wrong,report(submit,Kind::Fill,2,4)));
    assert(!counter.fence_and_close({1,1,1,0,account},std::array{open_first}) && counter.position_lots()==0);
    assert(counter.record(scope,report(submit,Kind::Accepted,2)));
  }
  assert(counter.fence_and_close({1,2,2,0,account},std::array{open_first}));
  auto next=f.session();
  {
    MemorySidecarV1 missing(storage.file,scope,Mode::RecoverExisting);
    assert(missing.restore_owner(next,counter,101)==Recovery::Unavailable);
  }
  {
    MemorySidecarV1 wrong(storage.file,scope,Mode::CreateNew);
    auto other=submit;
    other.delivery_sequence=1;
    ++other.plan.order_revision;
    assert(wrong.append(other));
    assert(wrong.restore_owner(next,counter,101)==Recovery::PrefixConflict);
  }
  assert(next.try_route(f.quote(2),106,out)==Status::ReconcileRequired);
  assert(!next.position_lots() && !next.reserved_lots());
  Storage fallback;
  MemorySidecarV1 clean(fallback.file,scope,Mode::CreateNew);
  for (int i=0;i<6;++i) {
    auto other=scope;
    if (!i) ++other.epoch;
    if (i==1) ++other.trading_day;
    if (i==2) ++other.account_id;
    if (i==4) ++other.book_id;
    if (i==5) ++other.feed_epoch;
    Counter incorrect(other,i==3 ? 9 : 8,64,512);
    const CounterQueryScopeV1 other_account{1,other.account_id,7,99,other.trading_day,
        31,90,7,other.epoch};
    assert(incorrect.fence_and_close({0,0,1,0,other_account}));
    assert(clean.restore_owner(next,incorrect,101)==Recovery::ScopeMismatch);
  }
  {
    runtime::HotPathIoScopeV1 hot;
    assert(clean.restore_owner(next,counter,101)==Recovery::Unavailable);
  }
  auto fresh=f.session();
  assert(clean.restore_owner(fresh,counter,101)==Recovery::PrefixConflict);
  // Only a new, independently reconciled snapshot can supersede a dispute.
  Counter resolved(scope,8,64,512);
  assert(resolved.record(scope,submit) && resolved.record(scope,report(submit,Kind::Accepted,2)));
  assert(resolved.fence_and_close({1,2,2,0,account},std::array{open_first}) && clean.restore_owner(next,resolved,101)==Recovery::Ready);
  assert(next.reserved_lots()==4 && next.pending()==2);
}

void cold_rebuild_accounts_for_previous_releases() {
  // A previous recovery may already have released a terminal reservation
  // before another order used the same account capacity.
  Fixture f;
  Storage storage;
  Counter first_cut(scope,8,64,512);
  Fact a{},b{},c{};
  {
    auto old=f.session(32);
    f.start(old);
    auto no_signal=f.quote(1);
    no_signal.ask_ticks=105;
    assert(old.try_route(no_signal,105,a)==Status::NoSignal);
    assert(old.try_route(f.quote(2),106,a)==Status::HandedOff);
    assert(old.try_route(f.quote(3),107,b)==Status::HandedOff);
    assert(first_cut.record(scope,a) && first_cut.record(scope,b));
    assert(first_cut.record(scope,report(a,Kind::Rejected,2)));
    assert(first_cut.record(scope,report(b,Kind::Accepted,3)) && first_cut.fence_and_close({2,4,3,0,account},std::array{rejected_first,open_second}));
  }
  MemorySidecarV1 cold(storage.file,scope,Mode::CreateNew);
  Counter counter(scope,8,64,512);
  {
    auto middle=f.session(32);
    assert(cold.restore_owner(middle,first_cut,103)==Recovery::Ready);
    assert(middle.reserved_lots()==4 && middle.position_lots()==0);
    assert(middle.try_route(f.quote(4),108,c)==Status::HandedOff);
    for (const auto& event:first_cut.facts()) assert(counter.record(scope,event));
    assert(counter.record(scope,c) && counter.record(scope,report(c,Kind::Accepted,4)));
    assert(counter.fence_and_close({3,6,4,0,account},std::array{open_second,rejected_first,
        Query{905,buy,100,4,0,4,State::Working}}));
  }
  auto next=f.session(32);
  assert(cold.restore_owner(next,counter,104)==Recovery::Ready);
  assert(next.reserved_lots()==8 && next.position_lots()==0);
}
void out_of_order_reports_remain_in_memory_until_contiguous() {
  Fixture f;
  auto o=f.session(8);
  f.start(o);
  Fact first{},out{};
  assert(o.try_route(f.quote(1),105,first)==Status::HandedOff);
  const auto late=report(first,Kind::Fill,4,1);
  const auto previous=report(first,Kind::Fill,3,1);
  assert(o.try_report(scope,late)==Status::ReportBuffered);
  assert(o.try_report(scope,late)==Status::ReportBuffered);
  assert(o.try_report(scope,previous)==Status::ReportBuffered);
  assert(o.try_apply_buffered()==Status::Unavailable);
  assert(o.pending()==1 && o.position_lots()==0 && o.reserved_lots()==4);
  assert(o.try_route(f.quote(2),106,out)==Status::ReconcileRequired);
  assert(o.try_cancel(86,91,out)==Status::CancelRequested);
  assert(o.try_report(scope,report(first,Kind::Accepted,2))==Status::ReportApplied);
  auto conflict=previous;
  ++conflict.lots;
  assert(o.try_report(scope,conflict)==Status::ReconcileRequired);
  assert(o.try_apply_buffered()==Status::ReportApplied && o.position_lots()==1);
  assert(o.try_apply_buffered()==Status::ReportApplied && o.position_lots()==2);
  assert(o.try_apply_buffered()==Status::Unavailable);
  assert(o.try_report(scope,late)==Status::Replay);
  assert(o.try_report(scope,report(first,Kind::Cancelled,5,2,91))==Status::ReportApplied);
  assert(o.pending()==6 && o.protected_slots()==2 && o.reserved_lots()==2);
  assert(o.try_route(f.quote(2),106,out)==Status::ReconcileRequired);
}
void protected_orders_need_no_synthetic_receipts_or_fills() {
  Fixture f;
  for (auto& slot:f.slots) {
    slot.risk_command_id=slot.oms_command_id=0;
    slot.execution_id=slot.fill_event_id=0;
  }
  assert(!f.make().healthy());
  Storage storage;
  Counter counter(scope,8,64,512);
  Fact first{},second{},out{};
  {
    auto old=f.session(24);
    assert(old.healthy());
    f.start(old);
    assert(old.try_route(f.quote(1),105,first)==Status::HandedOff);
    assert(old.try_route(f.quote(2),106,second)==Status::HandedOff);
    assert(counter.record(scope,first) && counter.record(scope,second));
    for (const auto& item:{report(first,Kind::Fill,2,1),report(second,Kind::Accepted,3)}) {
      assert(counter.record(scope,item) && old.try_report(scope,item)==Status::ReportApplied);
    }
  }
  assert(counter.fence_and_close({2,4,3,1,account},std::array{partial_first,open_second}));
  MemorySidecarV1 cold(storage.file,scope,Mode::CreateNew);
  auto next=f.session(24);
  assert(cold.restore_owner(next,counter,102)==Recovery::Ready);
  assert(next.position_lots()==1 && next.reserved_lots()==7);
  auto missing=report(first,Kind::Fill,4,1);
  missing.execution_id=0;
  assert(next.try_report(scope,missing)==Status::ReconcileRequired);
  missing.execution_id=602;
  assert(next.try_report(scope,missing)==Status::ReconcileRequired);
  assert(next.position_lots()==1 && next.reserved_lots()==7);
  assert(next.try_cancel(first.plan.plan_id,91,out)==Status::CancelRequested);
  assert(next.try_report(scope,report(first,Kind::Fill,4,1))==Status::ReportApplied);
  assert(next.position_lots()==2 && next.reserved_lots()==6);
}
} // namespace

int main() {
  protected_orders_need_no_synthetic_receipts_or_fills();
  bad_quote_preserves_existing_orders();
  invalid_order_binding_is_rejected_before_any_route();
  recover_entire_account_even_if_local_tail_is_absent();
  no_signal_tail_does_not_replay_old_decisions();
  incomplete_or_incompatible_evidence_stays_closed();
  cold_rebuild_accounts_for_previous_releases();
  protected_capacity_beats_new_risk();
  faults_block_risk_without_discarding_evidence();
  missing_or_conflicting_reports_isolate_new_risk();
  out_of_order_reports_remain_in_memory_until_contiguous();
}

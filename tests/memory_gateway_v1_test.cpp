#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <chrono>
#include <semaphore>
#include <thread>

namespace {
using namespace gtrader;
using namespace execution_projection;
using Receive=SimulatedCounterV1::Receive;
using Owner=InMemoryExecutionV1;
using Counter=SimulatedCounterV1;
using Status=InMemoryExecutionStatusV1;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
constexpr CounterCoverageV1 empty{0,0,1,0,account};
struct Fixture : test::MemoryFixture {
  auto session() const {
    return Owner(this->scope,8,stream,31,initial,orders,slots,24,strategy,reference,
                 MemoryProtectionV1{20241128,10,2,5});
  }
  void start(Owner& owner) const {
    Counter startup(::scope,8,1,1);
    assert(startup.fence_and_close(empty));
    assert(owner.start_empty(startup,99)==MemoryRecoveryV1::Ready);
  }
};
Fact fill(const Fact& order) {
  return {0,Kind::Fill,order.plan,order.quote_sequence,2,702,602,0,4,99};
}

void exclusive_binding_precedes_the_first_quote() {
  Fixture f;
  auto a=f.session(), b=f.session();
  Counter venue(scope,8,64,512),other(scope,8,64,512);
  assert(!a.bind_gateway(venue));
  f.start(a);
  f.start(b);
  auto wrong=scope;
  ++wrong.epoch;
  Counter mismatch(wrong,8,64,512),limit(scope,9,64,512),
      short_orders(scope,8,63,512),short_facts(scope,8,64,511),gap(scope,8,64,512);
  assert(!gap.fence_and_close({1,1,1,0,account}));
  assert(!a.bind_gateway(mismatch) && !a.bind_gateway(limit) && !a.bind_gateway(gap));
  assert(!a.bind_gateway(short_orders) && !a.bind_gateway(short_facts));
  {
    runtime::HotPathIoScopeV1 hot;
    assert(!a.bind_gateway(venue));
  }
  std::thread bad([&]{assert(!a.bind_gateway(venue));});
  bad.join();
  assert(a.bind_gateway(venue) && !a.bind_gateway(other) && !b.bind_gateway(venue));
  assert(!venue.fence_and_close(empty));
  Fact first{};
  assert(b.try_route(f.quote(1),105,first)==Status::HandedOff && !b.bind_gateway(other));
  // This program links only the memory target, including its request adapter.
  const CounterReferenceRangeV1 range{scope,5,100000000000ULL,64,65,301,902,1,802,86};
  assert(range.matches(scope,5,65,f.slots));
  {
    runtime::HotPathIoScopeV1 hot;
    assert(!range.matches(scope,5,65,f.slots));
    assert(range.reference(first)==range.first_ref);
  }
  assert(!venue.record(scope,first));
  assert(a.retire_gateway() && venue.fence_and_close(empty));
  assert(a.try_route(f.quote(1),105,first)==Status::Unavailable && first==Fact{});
}

void a_receiver_permit_cannot_move_between_venues_or_threads() {
  Fixture f;
  auto a=f.session(),b=f.session();
  Counter one(scope,8,64,512),two(scope,8,64,512);
  f.start(a);
  f.start(b);
  const auto first=a.bind_gateway(one),second=b.bind_gateway(two);
  assert(first && second);
  Fact sent{};
  assert(a.try_route(f.quote(1),105,sent)==Status::HandedOff);
  std::thread original([&] {
    assert(!one.bind_receiver(second) && !two.bind_receiver(first));
    assert(one.bind_receiver(first) && !one.bind_receiver(first));
  });
  original.join();
  std::thread other([&] {
    assert(two.bind_receiver(second));
    Fact out{};
    assert(!one.bind_receiver(first) && one.try_receive(106,out)==Receive::Rejected && out==Fact{});
    assert(!one.record(scope,fill(sent)));
  });
  other.join();
  assert(one.facts().empty() && !a.retire_gateway());
}

void no_unacknowledged_request_can_create_a_fill() {
  Fixture f;
  auto owner=f.session();
  Counter venue(scope,8,64,512);
  f.start(owner);
  const auto permit=owner.bind_gateway(venue);
  assert(permit);
  Fact first{},out{};
  assert(owner.try_route(f.quote(1),105,first)==Status::HandedOff);
  assert(!venue.bind_receiver(permit) && venue.try_receive(105,out)==Receive::Rejected && out==Fact{} &&
         !owner.retire_gateway());
  std::thread impostor([&] {
    assert(!venue.bind_receiver({}) && venue.try_receive(UINT64_MAX,out)==Receive::Rejected &&
           out==Fact{});
  });
  impostor.join();
  assert(!venue.record(scope,first) && !venue.record(scope,fill(first)));
  assert(owner.try_report(scope,fill(first))==Status::ReconcileRequired);
  assert(owner.reserved_lots()==4 && owner.position_lots()==0 && owner.pending()==1);
  std::thread receive([&]{
    assert(venue.bind_receiver(permit));
    Fact item{};
    assert(venue.try_receive(106,item)==Receive::Accepted && item==first);
    assert(!venue.record(scope,item) && !venue.record(scope,first));
    assert(venue.record(scope,fill(first)));
  });
  receive.join();
  auto wrong=fill(first);
  --wrong.price_ticks;
  assert(owner.try_report(scope,wrong)==Status::ReconcileRequired);
  assert(owner.try_report(scope,fill(first))==Status::ReportApplied);
  assert(owner.position_lots()==4 && owner.reserved_lots()==0);
  assert(owner.try_route(f.quote(2),106,out)==Status::ReconcileRequired && out==Fact{});
}

void in_flight_commands_and_reports_preserve_one_history() {
  Fixture f;
  auto owner=f.session();
  Counter venue(scope,8,64,512);
  f.start(owner);
  const auto permit=owner.bind_gateway(venue);
  assert(permit);
  Fact a{},b{},next{};
  assert(owner.try_route(f.quote(1),105,a)==Status::HandedOff);
  assert(owner.try_route(f.quote(2),106,b)==Status::HandedOff);
  std::binary_semaphore recorded{0},resume{0};
  std::thread receiver([&] {
    assert(venue.bind_receiver(permit));
    Fact item{};
    assert(venue.try_receive(106,item)==Receive::Accepted && item==a);
    assert(venue.try_record(scope,fill(a))==Counter::Record::Busy && venue.facts().size()==1);
    assert(venue.try_receive(107,item)==Receive::Accepted && item==b);
    assert(venue.record(scope,fill(a)) && venue.record(scope,fill(a)));
    recorded.release();
    assert(resume.try_acquire_for(std::chrono::seconds(5)));
    assert(venue.try_receive(108,item)==Receive::Accepted && item==next);
    assert(venue.try_receive(108,item)==Receive::Empty && item==Fact{});
  });
  assert(recorded.try_acquire_for(std::chrono::seconds(5)));
  assert(owner.try_route(f.quote(3),107,next)==Status::Backpressure && next==Fact{});
  assert(owner.try_cancel(86,91,next)==Status::Backpressure && next==Fact{});
  assert(owner.pending()==2 && owner.reserved_lots()==8);
  assert(owner.try_apply_gateway_report()==Status::ReportApplied);
  assert(owner.try_apply_gateway_report()==Status::Unavailable);
  assert(owner.try_report(scope,fill(a))==Status::Replay);
  assert(owner.try_route(f.quote(3),107,next)==Status::HandedOff && next.plan.plan_id==88);
  assert(!owner.retire_gateway());
  resume.release();
  receiver.join();
  assert(venue.facts().size()==4 && venue.facts()[2]==fill(a) && venue.facts()[3]==next);
  assert(owner.retire_gateway());
  assert(owner.try_cancel(87,92,next)==Status::Unavailable && next==Fact{});
  assert(owner.try_route(f.quote(4),108,next)==Status::Unavailable && next==Fact{});
}

void cancel_finality_preserves_late_fills_and_rejects_contradictions(bool enabled) {
  Fixture f;
  MemoryProtectionV1 policy{20241128,0,0,5};
  policy.terminal_cancels=enabled;
  Owner owner(f.scope,8,f.stream,31,f.initial,f.orders,f.slots,24,f.strategy,f.reference,policy);
  Counter venue(scope,8,64,512);
  f.start(owner);
  const auto permit=owner.bind_gateway(venue);
  Fact order{},withdraw{};
  assert(permit && owner.try_route(f.quote(1),105,order)==Status::HandedOff);
  assert(owner.try_cancel(order.plan.plan_id,991,withdraw)==Status::CancelRequested);
  const Fact cancelled{0,Kind::Cancelled,order.plan,1,2,702,0,991,4};
  const Fact late{0,Kind::Fill,order.plan,1,3,703,603,0,1,99};
  const Fact extra{0,Kind::Fill,order.plan,1,4,704,604,0,1,99};
  const CounterOrderQueryV1 query{902,contracts::Side::Buy,100,4,1,0,CounterOrderStatusV1::Cancelled};
  std::binary_semaphore sealed{0},resume{0};
  std::thread receiver([&] {
    Fact received{};
    assert(venue.bind_receiver(permit));
    assert(venue.try_receive(106,received)==Receive::Accepted && received==order);
    assert(venue.try_receive(107,received)==Receive::Accepted && received==withdraw);
    assert(venue.record(scope,cancelled) && venue.record(scope,late));
    auto wrong=scope;
    ++wrong.epoch;
    auto changed=query;
    changed.filled=0;
    assert(!venue.seal_cancel(wrong,query,991,3));
    assert(!venue.seal_cancel(scope,changed,991,3));
    assert(!venue.seal_cancel(scope,query,992,3));
    assert(!venue.seal_cancel(scope,query,991,2));
    assert(!venue.seal_cancel(scope,query,991,4));
    assert(venue.seal_cancel(scope,query,991,3)==enabled);
    assert(!venue.seal_cancel(scope,query,991,3));
    sealed.release();
    resume.acquire();
    assert(venue.record(scope,late));
    assert(venue.record(scope,extra)==!enabled);
  });
  sealed.acquire();
  assert(owner.try_apply_gateway_report()==Status::ReportApplied);
  assert(!owner.release_sealed_cancel(86) && owner.reserved_lots()==4);
  assert(owner.try_apply_gateway_report()==Status::ReportApplied);
  assert(owner.position_lots()==1 && owner.reserved_lots()==3 && owner.protected_slots()==3);
  assert(!owner.release_sealed_cancel(87));
  assert(owner.release_sealed_cancel(86)==enabled);
  assert(!owner.release_sealed_cancel(86) && owner.try_report(scope,late)==Status::Replay);
  assert(owner.reserved_lots()==(enabled ? 0 : 3) && owner.protected_slots()==(enabled ? 0 : 3));
  assert(owner.pending()==4 && owner.delivered()==0 && owner.remaining_order_slots()==63);
  resume.release();
  receiver.join();
  if (enabled) {
    Fact blocked{};
    assert(owner.try_route(f.quote(2),108,blocked)==Status::ReconcileRequired && blocked==Fact{});
    assert(owner.position_lots()==1 && owner.reserved_lots()==0 && venue.facts().size()==4);
  } else {
    assert(owner.try_apply_gateway_report()==Status::ReportApplied);
    assert(owner.position_lots()==2 && owner.reserved_lots()==2);
  }
}

void delayed_retry_cannot_rewind_quote_age() {
  Fixture f;
  auto owner=f.session();
  Counter venue(scope,8,64,512);
  f.start(owner);
  const auto permit=owner.bind_gateway(venue);
  Fact order{},out{};
  assert(permit && owner.try_route(f.quote(1),105,order)==Status::HandedOff);
  std::thread receiver([&] {
    Fact item{};
    assert(venue.bind_receiver(permit) && venue.try_receive(106,item)==Receive::Accepted);
    assert(venue.record(scope,fill(item)));
  });
  receiver.join();
  const auto next=f.quote(2);
  const auto late=next.exchange_time_ns+f.strategy.max_age_ns+1;
  assert(owner.try_route(next,late,out)==Status::Backpressure && out==Fact{});
  assert(owner.try_apply_gateway_report()==Status::ReportApplied);
  assert(owner.try_route(next,late-1,out)==Status::ReconcileRequired && out==Fact{});
  assert(owner.try_route(next,late,out)==Status::ReconcileRequired && out==Fact{});
  assert(owner.reserved_lots()==0 && owner.position_lots()==4 && venue.orders().size()==1);
}

void expiry_preserves_the_hold_and_does_not_block_protective_actions() {
  // Age checks use subtraction after ordering the instants. Adding a
  // duration to the exchange time would wrap near the clock limit.
  static_assert(MemoryDispatchTimeV1{UINT64_MAX-1,UINT64_MAX,UINT64_MAX,10}.fresh(UINT64_MAX,0));
  static_assert(!MemoryDispatchTimeV1{UINT64_MAX-1,UINT64_MAX,UINT64_MAX,10}.fresh(1,0));
  static_assert(!MemoryDispatchTimeV1{1,1,1,0}.fresh(1,0));
  Fixture f;
  auto owner=f.session();
  Counter venue(scope,8,64,512);
  f.start(owner);
  const auto permit=owner.bind_gateway(venue);
  assert(permit);
  Fact live{},expired{},withdraw{},protect{};
  assert(owner.try_route(f.quote(1),105,live)==Status::HandedOff);
  assert(owner.try_route(f.quote(2),106,expired)==Status::HandedOff);
  const auto deadline=f.quote(1).exchange_time_ns+f.strategy.max_age_ns;
  const auto late=f.quote(2).exchange_time_ns+f.strategy.max_age_ns+1;
  const Fact cancelled{0,Kind::Cancelled,live.plan,1,2,702,0,92,4};
  const Fact trade{0,Kind::Fill,live.plan,1,3,703,603,0,1,99};
  std::binary_semaphore checked{0},cancels{0};
  std::thread receiver([&] {
    assert(venue.bind_receiver(permit));
    Fact item{};
    assert(venue.try_receive(deadline,item)==Receive::Accepted && item==live);
    // The second book is just one tick too old at the source. Counting
    // from local arrival or evaluation instead would wrongly admit it.
    assert(venue.try_receive(late,item)==Receive::Isolated && item==Fact{});
    assert(venue.facts().size()==1 && venue.facts().front()==live &&
           venue.orders().size()==1 && venue.reserved_lots()==4);
    checked.release();
    assert(cancels.try_acquire_for(std::chrono::seconds(5)));
    // A cancel of the unreceived order precedes the legitimate cancel.
    // Neither a missing plan nor elapsed time may strand the latter.
    assert(venue.try_receive(late+100,item)==Receive::Isolated && item==Fact{});
    assert(venue.try_receive(late+101,item)==Receive::Accepted && item==protect);
    assert(venue.facts().size()==2 && venue.facts().back()==protect);
    assert(venue.record(scope,cancelled) && venue.record(scope,trade));
  });
  assert(checked.try_acquire_for(std::chrono::seconds(5)));
  Fact out=live;
  assert(owner.try_route(f.quote(3),late,out)==Status::ReconcileRequired && out==Fact{});
  assert(owner.pending()==2 && !owner.delivered() && owner.reserved_lots()==8 &&
         owner.protected_slots()==14 && owner.position_lots()==0);
  assert(owner.try_cancel(expired.plan.plan_id,91,withdraw)==Status::CancelRequested);
  assert(owner.try_cancel(live.plan.plan_id,92,protect)==Status::CancelRequested);
  cancels.release();
  receiver.join();
  assert(owner.try_report(scope,cancelled)==Status::ReportApplied);
  assert(owner.try_report(scope,trade)==Status::ReportApplied);
  assert(owner.try_report(scope,trade)==Status::Replay);
  assert(owner.pending()==6 && !owner.delivered() && owner.reserved_lots()==7 &&
         owner.position_lots()==1 && owner.healthy());
}

void receiver_clock_rollback_also_stops_already_queued_submits() {
  Fixture f;
  auto owner=f.session();
  Counter venue(scope,8,64,512);
  f.start(owner);
  const auto permit=owner.bind_gateway(venue);
  Fact first{},second{};
  assert(permit && owner.try_route(f.quote(1),105,first)==Status::HandedOff);
  assert(owner.try_route(f.quote(2),106,second)==Status::HandedOff);
  std::thread receiver([&] {
    assert(venue.bind_receiver(permit));
    Fact item=first;
    assert(venue.try_receive(104,item)==Receive::Isolated && item==Fact{});
    // The clock catches up while both orders would still be fresh.
    item=second;
    assert(venue.try_receive(107,item)==Receive::Isolated && item==Fact{} && venue.facts().empty());
  });
  receiver.join();
  Fact out{};
  assert(owner.try_route(f.quote(3),108,out)==Status::ReconcileRequired && out==Fact{});
  assert(owner.reserved_lots()==8 && owner.pending()==2 && !owner.delivered());
  assert(owner.retire_gateway());
  assert(!venue.fence_and_close(empty) && !venue.claim_recovery());
}

void receiver_time_cannot_go_back_between_two_valid_submits() {
  Fixture f;
  auto owner=f.session();
  Counter venue(scope,8,64,512);
  f.start(owner);
  const auto permit=owner.bind_gateway(venue);
  Fact first{},second{};
  assert(permit && owner.try_route(f.quote(1),105,first)==Status::HandedOff);
  assert(owner.try_route(f.quote(2),106,second)==Status::HandedOff);
  std::thread receiver([&] {
    Fact item{};
    assert(venue.bind_receiver(permit));
    assert(venue.try_receive(110,item)==Receive::Accepted && item==first);
    // Both quotes look fresh taken separately. The receiver clock moved backwards.
    assert(venue.try_receive(109,item)==Receive::Isolated && item==Fact{});
    assert(venue.facts().size()==1 && venue.facts()[0]==first);
  });
  receiver.join();
  assert(owner.pending()==2 && owner.reserved_lots()==8);
}

void cancel_observation_prevents_resurrecting_a_stale_submit() {
  Fixture f;
  auto owner=f.session();
  Counter venue(scope,8,64,512);
  f.start(owner);
  const auto permit=owner.bind_gateway(venue);
  Fact first{},cancel{},second{};
  assert(permit && owner.try_route(f.quote(1),105,first)==Status::HandedOff);
  assert(owner.try_cancel(first.plan.plan_id,91,cancel)==Status::CancelRequested);
  assert(owner.try_route(f.quote(2),107,second)==Status::HandedOff);
  std::thread receiver([&] {
    Fact item{};
    assert(venue.bind_receiver(permit));
    assert(venue.try_receive(106,item)==Receive::Accepted && item==first);
    assert(venue.try_receive(120,item)==Receive::Accepted && item==cancel);
    // A receiver that saw 120 cannot make the second book fresh again.
    assert(venue.try_receive(109,item)==Receive::Isolated && item==Fact{});
    assert(venue.try_receive(121,item)==Receive::Empty && item==Fact{});
    assert(venue.facts().size()==2 && venue.orders().size()==1);
  });
  receiver.join();
  assert(owner.pending()==3 && owner.reserved_lots()==8);
}

void destroyed_receiver_cannot_be_replaced_or_silently_bypassed() {
  Fixture f;
  auto owner=f.session();
  f.start(owner);
  {
    Counter venue(scope,8,64,512);
    const auto permit=owner.bind_gateway(venue);
    assert(permit);
  }
  Counter replacement(scope,8,64,512);
  assert(!owner.bind_gateway(replacement));
  Fact first{};
  assert(owner.try_route(f.quote(1),105,first)==Status::Unavailable);
  assert(first==Fact{} && !owner.pending() && owner.reserved_lots()==0);
}
void stopping_the_sender_preserves_the_final_counter_report() {
  Fixture f;
  auto owner=f.session();
  Counter venue(scope,8,64,512);
  f.start(owner);
  const auto permit=owner.bind_gateway(venue);
  assert(permit);
  Fact sent{},observed{};
  assert(owner.try_route(f.quote(1),105,sent)==Status::HandedOff);
  std::binary_semaphore received{0},stopped{0};
  std::thread receiver([&] {
    assert(venue.bind_receiver(permit));
    assert(venue.try_receive(106,observed)==Receive::Accepted && observed==sent);
    received.release();
    assert(stopped.try_acquire_for(std::chrono::seconds(5)));
    assert(venue.record(scope,fill(observed)));
  });
  assert(received.try_acquire_for(std::chrono::seconds(5)));
  assert(owner.retire_gateway());
  Fact denied{};
  assert(owner.try_route(f.quote(2),106,denied)==Status::Unavailable && denied==Fact{});
  stopped.release();
  receiver.join();
  const auto late=fill(sent);
  assert(owner.try_report(scope,late)==Status::ReportApplied);
  assert(owner.try_report(scope,late)==Status::Replay && owner.position_lots()==4);
  constexpr std::array rows{CounterOrderQueryV1{902,contracts::Side::Buy,100,4,4,0,
      CounterOrderStatusV1::Filled}};
  assert(venue.fence_and_close({1,2,2,4,account},rows) && venue.claim_recovery());
}
void a_rejected_report_never_consumes_the_next_source_or_cancel_turn() {
  Fixture f;
  auto owner=f.session();
  Counter venue(scope,8,64,512);
  f.start(owner);
  const auto permit=owner.bind_gateway(venue);
  assert(permit);
  Fact first{},cancel{};
  assert(owner.try_route(f.quote(1),105,first)==Status::HandedOff);
  std::thread receiver([&] {
    assert(venue.bind_receiver(permit));
    Fact observed{};
    assert(venue.try_receive(106,observed)==Receive::Accepted && observed==first);
    Fact bad{0,Kind::Accepted,first.plan,1,2,f.initial.event_id};
    assert(!venue.record(scope,bad) && venue.facts().size()==1);
    bad.event_id=702;
    assert(venue.record(scope,bad));
  });
  receiver.join();
  std::thread replacement([&] {
    Fact out{};
    assert(!venue.bind_receiver(permit) && venue.try_receive(107,out)==Receive::Rejected);
  });
  replacement.join();
  const Fact accepted{0,Kind::Accepted,first.plan,1,2,702};
  assert(owner.try_report(scope,accepted)==Status::ReportApplied);
  assert(owner.try_cancel(86,91,cancel)==Status::CancelRequested);
}

void losing_the_owner_must_not_release_a_queued_order() {
  Fixture f;
  Counter venue(scope,8,64,512);
  std::thread receiver;
  std::binary_semaphore ready{0},lost{0};
  {
    auto owner=f.session();
    f.start(owner);
    const auto permit=owner.bind_gateway(venue);
    assert(permit);
    receiver=std::thread([&,permit] {
      assert(venue.bind_receiver(permit));
      Fact out{};
      assert(venue.try_receive(104,out)==Receive::Empty);
      ready.release();
      assert(lost.try_acquire_for(std::chrono::seconds(5)));
      assert(venue.try_receive(106,out)==Receive::Rejected && out==Fact{});
    });
    assert(ready.try_acquire_for(std::chrono::seconds(5)));
    Fact sent{};
    assert(owner.try_route(f.quote(1),105,sent)==Status::HandedOff);
  }
  lost.release();
  receiver.join();
  assert(venue.facts().empty() && !venue.fence_and_close(empty));
}
} // namespace

int main() {
  a_receiver_permit_cannot_move_between_venues_or_threads();
  losing_the_owner_must_not_release_a_queued_order();
  a_rejected_report_never_consumes_the_next_source_or_cancel_turn();
  exclusive_binding_precedes_the_first_quote();
  stopping_the_sender_preserves_the_final_counter_report();
  no_unacknowledged_request_can_create_a_fill();
  in_flight_commands_and_reports_preserve_one_history();
  cancel_finality_preserves_late_fills_and_rejects_contradictions(false);
  cancel_finality_preserves_late_fills_and_rejects_contradictions(true);
  delayed_retry_cannot_rewind_quote_age();
  expiry_preserves_the_hold_and_does_not_block_protective_actions();
  receiver_clock_rollback_also_stops_already_queued_submits();
  receiver_time_cannot_go_back_between_two_valid_submits();
  cancel_observation_prevents_resurrecting_a_stale_submit();
  destroyed_receiver_cannot_be_replaced_or_silently_bypassed();
}

#include <gtrader/trading_sim/preallocated_risk_oms_v1.hpp>
#include <gtrader/execution/correction_v2.hpp>
#include <gtrader/runtime/in_memory_partition_executor_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include "durable_risk_trace_marker.hpp"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <atomic>
#include <cstdlib>
#include <fcntl.h>
#include <limits>
#include <new>
#include <thread>
#include <unistd.h>

namespace {
thread_local bool count_allocation{};
thread_local std::size_t allocation_count{};
}
void* operator new(std::size_t size) {
  if (count_allocation) ++allocation_count;
  if (void* value=std::malloc(size)) return value;
  throw std::bad_alloc();
}
void operator delete(void* value) noexcept { std::free(value); }
void operator delete(void* value,std::size_t) noexcept { std::free(value); }

int main() {
  using namespace gtrader;
  trading_sim::PreallocatedRiskOmsV1 state(1,1,2,2,4);
  assert(state.healthy());
  assert(state.preload_limit({1,10,99},5));
  assert(state.preload_order({1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(state.seal());
  const auto fingerprint=state.preload_fingerprint(7,11);
  assert(fingerprint && *fingerprint);
  trading_sim::PreallocatedRiskOmsV1 same_preload(1,1,2,2,4);
  assert(same_preload.preload_limit({1,10,99},5));
  assert(same_preload.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(same_preload.seal());
  assert(same_preload.preload_fingerprint(7,11)==fingerprint);
  assert(same_preload.preload_fingerprint(7,12)!=fingerprint);
  trading_sim::PreallocatedRiskOmsV1 changed_capacity(1,1,2,2,5);
  assert(changed_capacity.preload_limit({1,10,99},5));
  assert(changed_capacity.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(changed_capacity.seal());
  assert(changed_capacity.preload_fingerprint(7,11)!=fingerprint);
  trading_sim::PreallocatedRiskOmsV1 changed_limit(1,1,2,2,4);
  assert(changed_limit.preload_limit({1,10,99},6));
  assert(changed_limit.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(changed_limit.seal());
  assert(changed_limit.preload_fingerprint(7,11)!=fingerprint);
  trading_sim::PreallocatedRiskOmsV1 changed_first_token(1,1,2,2,4,2);
  assert(changed_first_token.preload_limit({1,10,99},5));
  assert(changed_first_token.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(changed_first_token.seal());
  assert(changed_first_token.preload_fingerprint(7,11)!=fingerprint);
  const contracts::ExecutionIntentV1 intent{
      100,1,10,3,7,99,contracts::Side::Buy,100,4,0};
  const trading_sim::RiskOmsCommandV1 command{
      1,11,intent,901,1,801};
  const auto prepared=state.prepare(command);
  assert(prepared.status()==trading_sim::RiskOmsStatusV1::Ready);
  assert(prepared.recordable() && prepared.prospective_token()==1);
  const auto result=state.apply(prepared);
  assert(result.status==trading_sim::RiskOmsStatusV1::Applied);
  assert(state.preload_fingerprint(7,11)==fingerprint);
  assert(result.admission && result.admission->token==1);
  assert(result.hold && result.hold->order==901 &&
         result.hold->lots==4);
  assert(state.reserved_lots({1,10,99})==4);
  assert(state.hold_view(1,801) && state.hold_view(1,801)->lots==4);
  assert(!state.preload_limit({1,10,99},6));
  assert(!state.preload_order({1,902,1,10,7,99,1,contracts::Side::Buy}));
  assert(!state.seal());
  assert(!trading_sim::PreallocatedRiskOmsV1(0,1,1,1,1).healthy());
  assert(!trading_sim::PreallocatedRiskOmsV1(1,1,1,1,65537).healthy());
  assert(!trading_sim::PreallocatedRiskOmsV1(1,1,1,1,1,0).healthy());
  const auto view=state.order_view(1,901);
  assert(view && view->external==4 && view->available()==0);
  const auto replay=state.prepare(command);
  assert(replay.status()==trading_sim::RiskOmsStatusV1::Replay);
  assert(!replay.recordable() && !replay.prospective_token());
  const auto replayed=state.apply(replay);
  assert(replayed.status==trading_sim::RiskOmsStatusV1::Replay);
  assert(replayed.admission && replayed.admission->token==1);
  assert(state.reserved_lots({1,10,99})==4);

  trading_sim::PreallocatedRiskOmsV1 rejected(1,2,2,2,2);
  assert(rejected.preload_limit({1,10,99},3));
  assert(rejected.preload_order({1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(rejected.preload_order({1,902,1,10,7,99,2,contracts::Side::Buy}));
  assert(rejected.seal());
  const auto rejected_plan=rejected.prepare(command);
  assert(rejected_plan.status()==trading_sim::RiskOmsStatusV1::LimitExceeded);
  assert(rejected_plan.recordable() && !rejected_plan.prospective_token());
  assert(rejected.apply(rejected_plan).status==
         trading_sim::RiskOmsStatusV1::LimitExceeded);
  auto accepted_after_rejection=command;
  accepted_after_rejection.risk_command_id=2;
  accepted_after_rejection.oms_command_id=12;
  accepted_after_rejection.intent.intent_id=101;
  accepted_after_rejection.intent.open_quantity_lots=2;
  accepted_after_rejection.order_id=902;
  accepted_after_rejection.reservation_id=802;
  assert(rejected.apply(rejected.prepare(accepted_after_rejection)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  assert(rejected.reserved_lots({1,10,99})==2);
  assert(rejected.prepare(command).status()==
         trading_sim::RiskOmsStatusV1::LimitExceeded);
  auto new_ids=command;
  new_ids.risk_command_id=3;
  new_ids.oms_command_id=13;
  assert(rejected.prepare(new_ids).status()==
         trading_sim::RiskOmsStatusV1::IdempotencyConflict);
  auto partial_reuse=accepted_after_rejection;
  partial_reuse.risk_command_id=1;
  assert(rejected.prepare(partial_reuse).status()==
         trading_sim::RiskOmsStatusV1::IdempotencyConflict);
  auto full_receipts=accepted_after_rejection;
  full_receipts.risk_command_id=3;
  full_receipts.oms_command_id=13;
  full_receipts.intent.intent_id=102;
  assert(rejected.prepare(full_receipts).status()==
         trading_sim::RiskOmsStatusV1::Backpressure);

  trading_sim::PreallocatedRiskOmsV1 conflict_state(1,2,2,2,2);
  assert(conflict_state.preload_limit({1,10,99},3));
  assert(conflict_state.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(conflict_state.preload_order(
      {1,902,1,10,7,99,2,contracts::Side::Buy}));
  assert(conflict_state.seal());
  assert(conflict_state.apply(conflict_state.prepare(command)).status==
         trading_sim::RiskOmsStatusV1::LimitExceeded);
  assert(conflict_state.apply(conflict_state.prepare(new_ids)).status==
         trading_sim::RiskOmsStatusV1::IdempotencyConflict);
  assert(conflict_state.apply(
      conflict_state.prepare(accepted_after_rejection)).status==
      trading_sim::RiskOmsStatusV1::Applied);

  trading_sim::PreallocatedRiskOmsV1 stale(1,2,2,2,3);
  assert(stale.preload_limit({1,10,99},10));
  assert(stale.preload_order({1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(stale.preload_order({1,902,1,10,7,99,2,contracts::Side::Buy}));
  assert(stale.seal());
  auto second=accepted_after_rejection;
  const auto first_prepared=stale.prepare(command);
  const auto second_prepared=stale.prepare(second);
  assert(first_prepared.status()==trading_sim::RiskOmsStatusV1::Ready);
  assert(second_prepared.status()==trading_sim::RiskOmsStatusV1::Ready);
  assert(stale.apply(first_prepared).status==
         trading_sim::RiskOmsStatusV1::Applied);
  assert(stale.apply(second_prepared).status==
         trading_sim::RiskOmsStatusV1::StalePrepared);
  assert(stale.reserved_lots({1,10,99})==4);
  assert(stale.apply(stale.prepare(second)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  assert(stale.reserved_lots({1,10,99})==6);
  auto no_capacity=command;
  no_capacity.risk_command_id=3;
  no_capacity.oms_command_id=13;
  no_capacity.intent.intent_id=103;
  no_capacity.reservation_id=803;
  assert(stale.prepare(no_capacity).status()==
         trading_sim::RiskOmsStatusV1::NoCapacity);
  auto wrong_revision=no_capacity;
  wrong_revision.order_revision=2;
  assert(stale.prepare(wrong_revision).status()==
         trading_sim::RiskOmsStatusV1::StaleRevision);
  auto wrong_side=no_capacity;
  wrong_side.intent.side=contracts::Side::Sell;
  assert(stale.prepare(wrong_side).status()==
         trading_sim::RiskOmsStatusV1::ScopeMismatch);
  std::atomic<trading_sim::RiskOmsStatusV1> wrong_thread{};
  std::thread outsider([&] {
    const auto wrong_plan=stale.prepare(no_capacity);
    wrong_thread.store(wrong_plan.status());
    assert(!wrong_plan.recordable() &&
           !wrong_plan.prospective_token());
    assert(!stale.order_view(1,901));
    assert(stale.apply(first_prepared).status==
           trading_sim::RiskOmsStatusV1::WrongThread);
  });
  outsider.join();
  assert(wrong_thread.load()==trading_sim::RiskOmsStatusV1::WrongThread);

  trading_sim::PreallocatedRiskOmsV1 saturated(1,2,1,1,2);
  assert(saturated.preload_limit({1,10,99},10));
  assert(saturated.preload_order({1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(saturated.preload_order({1,902,1,10,7,99,2,contracts::Side::Buy}));
  assert(saturated.seal());
  assert(saturated.apply(saturated.prepare(command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  const auto saturated_plan=saturated.prepare(second);
  assert(saturated_plan.status()==
         trading_sim::RiskOmsStatusV1::Backpressure);
  assert(!saturated_plan.recordable() &&
         !saturated_plan.prospective_token());
  assert(saturated.apply(saturated_plan).status==
         trading_sim::RiskOmsStatusV1::Backpressure);
  auto invalid_after_pressure=second;
  invalid_after_pressure.risk_command_id=3;
  invalid_after_pressure.oms_command_id=13;
  invalid_after_pressure.intent.intent_id=103;
  invalid_after_pressure.intent.book_id=0;
  assert(saturated.prepare(invalid_after_pressure).status()==
         trading_sim::RiskOmsStatusV1::Invalid);
  assert(saturated.reserved_lots({1,10,99})==4);

  trading_sim::PreallocatedRiskOmsV1 exhausted(
      1,1,1,1,1,std::numeric_limits<std::uint64_t>::max());
  assert(exhausted.preload_limit({1,10,99},5));
  assert(exhausted.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(exhausted.seal());
  const auto exhausted_plan=exhausted.prepare(command);
  assert(exhausted_plan.status()==
         trading_sim::RiskOmsStatusV1::TokenExhausted);
  assert(exhausted_plan.recordable() &&
         !exhausted_plan.prospective_token());
  assert(exhausted.reserved_lots({1,10,99})==0);

  trading_sim::PreallocatedRiskOmsV1 near_exhausted(
      1,2,2,2,2,std::numeric_limits<std::uint64_t>::max()-1);
  assert(near_exhausted.preload_limit({1,10,99},10));
  assert(near_exhausted.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(near_exhausted.preload_order(
      {1,902,1,10,7,99,2,contracts::Side::Buy}));
  assert(near_exhausted.seal());
  const auto last_token_plan=near_exhausted.prepare(command);
  assert(last_token_plan.status()==trading_sim::RiskOmsStatusV1::Ready &&
         last_token_plan.recordable() &&
         last_token_plan.prospective_token()==
             std::numeric_limits<std::uint64_t>::max()-1);
  assert(near_exhausted.apply(last_token_plan).admission->token==
         std::numeric_limits<std::uint64_t>::max()-1);
  const auto no_more_tokens=near_exhausted.prepare(
      accepted_after_rejection);
  assert(no_more_tokens.status()==
         trading_sim::RiskOmsStatusV1::TokenExhausted);
  assert(no_more_tokens.recordable() &&
         !no_more_tokens.prospective_token());

  trading_sim::PreallocatedRiskOmsV1 partial(1,1,2,2,2);
  assert(partial.preload_limit({1,10,99},10));
  assert(partial.preload_order(
      {1,901,1,10,7,99,8,contracts::Side::Buy}));
  assert(partial.seal());
  assert(partial.apply(partial.prepare(command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  const auto partial_view=partial.order_view(1,901);
  assert(partial_view && partial_view->external==4 &&
         partial_view->available()==4);
  auto second_partial=command;
  second_partial.risk_command_id=2;
  second_partial.oms_command_id=12;
  second_partial.intent.intent_id=101;
  second_partial.reservation_id=802;
  assert(partial.apply(partial.prepare(second_partial)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  assert(partial.order_view(1,901)->external==8);
  assert(partial.order_view(1,901)->available()==0);
  assert(partial.reserved_lots({1,10,99})==8);

  trading_sim::PreallocatedRiskOmsV1 huge(1,1,1,1,1);
  const auto max=std::numeric_limits<std::uint64_t>::max();
  assert(huge.preload_limit({1,10,99},max));
  assert(huge.preload_order(
      {1,901,1,10,7,99,max,contracts::Side::Buy}));
  assert(huge.seal());
  auto huge_command=command;
  huge_command.intent.open_quantity_lots=max;
  assert(huge.apply(huge.prepare(huge_command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  assert(huge.reserved_lots({1,10,99})==max);
  assert(huge.order_view(1,901)->available()==0);

  std::atomic<std::uint64_t> storage_calls{};
  runtime::GuardedStoragePortV1 storage(&storage_calls,
      [](void* context) noexcept {
        static_cast<std::atomic<std::uint64_t>*>(context)->fetch_add(1);
        return true;
      });
  runtime::InMemoryPartitionExecutorV1 queue(1,7,9,1,2);
  assert(queue.bind_producer() && queue.bind_owner());
  assert(queue.try_submit({1,1,7,9,1,1,1,1})==
         runtime::PartitionSubmitStatusV1::Accepted);
  trading_sim::PreallocatedRiskOmsV1 hot_state(1,1,1,1,2);
  assert(hot_state.preload_limit({1,10,99},5));
  assert(hot_state.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(hot_state.seal());
  struct Callback {
    trading_sim::PreallocatedRiskOmsV1* state;
    trading_sim::RiskOmsCommandV1 command;
    trading_sim::PreparedRiskOmsV1 prepared;
    trading_sim::RiskOmsResultV1 result;
    runtime::GuardedStoragePortV1* storage;
  } callback{&hot_state,command,{}, {},&storage};
  runtime::PartitionTransitionV1 transition{
      &callback,
      [](void* context,const runtime::EventEnvelopeV1&) noexcept {
        auto& c=*static_cast<Callback*>(context);
        assert(runtime::HotPathIoScopeV1::active());
        assert(!c.storage->try_perform());
        c.prepared=c.state->prepare(c.command);
        return true;
      },
      [](void* context,const runtime::EventEnvelopeV1&) noexcept {
        auto& c=*static_cast<Callback*>(context);
        c.result=c.state->apply(c.prepared);
      }};
  count_allocation=true;
  assert(queue.drain_one(transition)==runtime::PartitionDrainStatusV1::Drained);
  assert(queue.try_submit({2,1,7,9,2,1,1,1})==
         runtime::PartitionSubmitStatusV1::Accepted);
  callback.command=command;
  callback.command.risk_command_id=2;
  callback.command.oms_command_id=12;
  callback.command.intent.intent_id=101;
  callback.command.intent.book_id=0;
  assert(queue.drain_one(transition)==runtime::PartitionDrainStatusV1::Drained);
  count_allocation=false;
  assert(allocation_count==0 && callback.result.status==
         trading_sim::RiskOmsStatusV1::Invalid);
  assert(!queue.faulted());
  assert(storage.denied_attempts()==2 && storage_calls.load()==0);
  assert(hot_state.reserved_lots({1,10,99})==4);

  trading_sim::PreallocatedRiskOmsV1 concurrent(1,100,100,100,100);
  assert(concurrent.preload_limit({1,10,99},100));
  for (std::uint64_t id=1;id<=100;++id)
    assert(concurrent.preload_order(
        {1,1000+id,1,10,7,99,1,contracts::Side::Buy}));
  assert(concurrent.seal());
  std::atomic<bool> concurrent_done{};
  std::atomic<bool> owner_running{};
  std::atomic<bool> outsider_observed{};
  std::atomic<bool> wrong_thread_rejected{true};
  std::thread concurrent_outsider([&] {
    while (!concurrent_done.load(std::memory_order_acquire)) {
      if (concurrent.prepare(command).status()!=
          trading_sim::RiskOmsStatusV1::WrongThread)
        wrong_thread_rejected.store(false,std::memory_order_relaxed);
      if (owner_running.load(std::memory_order_acquire))
        outsider_observed.store(true,std::memory_order_release);
    }
  });
  owner_running.store(true,std::memory_order_release);
  while (!outsider_observed.load(std::memory_order_acquire))
    std::this_thread::yield();
  for (std::uint64_t id=1;id<=100;++id) {
    auto next=command;
    next.risk_command_id=id;
    next.oms_command_id=100+id;
    next.intent.intent_id=200+id;
    next.intent.open_quantity_lots=1;
    next.order_id=1000+id;
    next.reservation_id=300+id;
    assert(concurrent.apply(concurrent.prepare(next)).status==
           trading_sim::RiskOmsStatusV1::Applied);
  }
  owner_running.store(false,std::memory_order_release);
  concurrent_done.store(true,std::memory_order_release);
  concurrent_outsider.join();
  assert(wrong_thread_rejected.load(std::memory_order_relaxed));
  assert(concurrent.reserved_lots({1,10,99})==100);

  trading_sim::PreallocatedRiskOmsV1 fills(1,1,1,1,1,1,2,1);
  assert(fills.healthy());
  assert(fills.preload_limit({1,10,99},4));
  assert(fills.preload_order({1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(fills.seal());
  assert(fills.apply(fills.prepare(command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  trading_sim::BoundTradeV1 trade{};
  trade.report.envelope={41,1,7,70,1,500,0,1};
  trade.report.execution_id=101;
  trade.report.order_id=901;
  trade.report.order_revision=1;
  trade.report.account_id=10;
  trade.report.venue_session_id=31;
  trade.report.venue_id=7;
  trade.report.instrument_id=99;
  trade.report.side=contracts::Side::Buy;
  trade.report.quantity_lots=2;
  trade.report.price_ticks=100;
  trade.route_plan_id=500;
  trade.expected_venue_session_id=31;
  trade.risk_token=1;
  trade.reservation_id=801;
  auto wrong_plan=trade;
  wrong_plan.route_plan_id=501;
  assert(fills.prepare_trade(wrong_plan).status()==
         trading_sim::TradeApplyStatusV1::ScopeMismatch);
  auto wrong_token=trade;
  wrong_token.risk_token=2;
  assert(fills.prepare_trade(wrong_token).status()==
         trading_sim::TradeApplyStatusV1::MissingAdmission);
  auto wrong_reservation=trade;
  wrong_reservation.reservation_id=802;
  assert(fills.prepare_trade(wrong_reservation).status()==
         trading_sim::TradeApplyStatusV1::ScopeMismatch);
  std::atomic<trading_sim::TradeApplyStatusV1> off_thread_trade{};
  std::thread trade_outsider([&] {
    off_thread_trade.store(fills.prepare_trade(trade).status());
    assert(!fills.position_lots(1,10,99));
  });
  trade_outsider.join();
  assert(off_thread_trade.load()==
         trading_sim::TradeApplyStatusV1::WrongThread);
  assert(fills.prepare_trade(trade).status()==
         trading_sim::TradeApplyStatusV1::Ready);
  trading_sim::TradeApplyStatusV1 first_trade{};
  count_allocation=true;
  {
    runtime::HotPathIoScopeV1 io_scope;
    assert(!storage.try_perform());
    first_trade=fills.apply_trade(fills.prepare_trade(trade));
  }
  count_allocation=false;
  assert(allocation_count==0 && storage.denied_attempts()==3 &&
         storage_calls.load()==0);
  assert(first_trade==trading_sim::TradeApplyStatusV1::Applied);
  assert(fills.reserved_lots({1,10,99})==2);
  assert(fills.hold_view(1,801)->lots==2);
  assert(fills.order_view(1,901)->external==2);
  assert(fills.order_view(1,901)->executed==2);
  assert(fills.position_lots(1,10,99)==2);
  assert(!fills.grc1_compatible());
  assert(fills.prepare_trade(trade).status()==
         trading_sim::TradeApplyStatusV1::Replay);
  assert(fills.apply_trade(fills.prepare_trade(trade))==
         trading_sim::TradeApplyStatusV1::Replay);
  auto changed_price=trade;
  changed_price.report.price_ticks=101;
  assert(fills.prepare_trade(changed_price).status()==
         trading_sim::TradeApplyStatusV1::IdempotencyConflict);
  auto wrong_session=trade;
  wrong_session.report.execution_id=102;
  wrong_session.report.envelope.event_id=42;
  wrong_session.report.envelope.producer_sequence=2;
  wrong_session.report.venue_session_id=32;
  assert(fills.prepare_trade(wrong_session).status()==
         trading_sim::TradeApplyStatusV1::ScopeMismatch);
  auto too_many=trade;
  too_many.report.execution_id=102;
  too_many.report.envelope.event_id=42;
  too_many.report.envelope.producer_sequence=2;
  too_many.report.quantity_lots=3;
  assert(fills.prepare_trade(too_many).status()==
         trading_sim::TradeApplyStatusV1::Overfill);
  auto second_trade=too_many;
  second_trade.report.quantity_lots=2;
  assert(fills.apply_trade(fills.prepare_trade(second_trade))==
         trading_sim::TradeApplyStatusV1::Applied);
  assert(fills.reserved_lots({1,10,99})==0);
  assert(fills.position_lots(1,10,99)==4);
  assert(fills.order_view(1,901)->executed==4);
  assert(fills.prepare_trade(too_many).status()==
         trading_sim::TradeApplyStatusV1::IdempotencyConflict);

  // A correction must restore the same reservation liability and reverse the
  // owner position only for the exact durable source identity of its fill.
  trading_sim::PreallocatedRiskOmsV1 corrected(1,1,1,1,1,1,1,1);
  assert(corrected.preload_limit({1,10,99},8));
  assert(corrected.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(corrected.seal());
  assert(corrected.apply(corrected.prepare(command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  auto correction_fill=trade;
  correction_fill.source_key={1,70,7,42,41};
  auto wrong_source_fill=correction_fill;
  wrong_source_fill.source_key.producer_id=71;
  assert(corrected.prepare_trade(wrong_source_fill).status()==
         trading_sim::TradeApplyStatusV1::ScopeMismatch);
  assert(corrected.apply_trade(corrected.prepare_trade(correction_fill))==
         trading_sim::TradeApplyStatusV1::Applied);
  execution::ExecutionCorrectionV2 reverse{};
  reverse.source_event_id=51;
  reverse.tenant_id=1;
  reverse.venue_id=7;
  reverse.producer_id=90;
  reverse.source_epoch=42;
  reverse.producer_sequence=2;
  reverse.correction_id=900;
  reverse.target_source_event_id=41;
  reverse.target={1,7,31,101};
  reverse.predecessor_revision=0;
  reverse.revision=1;
  reverse.kind=execution::CorrectionKindV2::Reverse;
  reverse.source_key={1,90,7,42,51};
  reverse.target_source_key={1,70,7,42,41};
  assert(corrected.prepare_correction(reverse).status()==
         trading_sim::CorrectionApplyStatusV1::Ready);
  const auto stale_correction=corrected.prepare_correction(reverse);
  assert(corrected.begin_external_cancel(1,801,700)==
         trading_sim::CancelRequestStatusV1::Accepted);
  assert(corrected.apply_correction(stale_correction)==
         trading_sim::CorrectionApplyStatusV1::StalePrepared);
  assert(corrected.reserved_lots({1,10,99})==2);
  assert(corrected.order_view(1,901)->executed==2);
  auto wrong_epoch_correction=reverse;
  wrong_epoch_correction.source_epoch=43;
  wrong_epoch_correction.source_key.epoch=43;
  wrong_epoch_correction.target_source_key.epoch=43;
  assert(corrected.prepare_correction(wrong_epoch_correction).status()==
         trading_sim::CorrectionApplyStatusV1::ScopeMismatch);
  const auto reverse_plan=corrected.prepare_correction(reverse);
  const auto allocations_before_correction=allocation_count;
  trading_sim::CorrectionApplyStatusV1 reverse_result{};
  count_allocation=true;
  {
    runtime::HotPathIoScopeV1 io_scope;
    reverse_result=corrected.apply_correction(reverse_plan);
  }
  count_allocation=false;
  assert(allocation_count==allocations_before_correction &&
         reverse_result==trading_sim::CorrectionApplyStatusV1::Applied);
  assert(corrected.reserved_lots({1,10,99})==4);
  assert(corrected.hold_view(1,801)->lots==4);
  assert(corrected.order_view(1,901)->executed==0);
  assert(corrected.order_view(1,901)->external==4);
  assert(corrected.position_lots(1,10,99)==0);
  assert(corrected.apply_correction(
      corrected.prepare_correction(reverse))==
      trading_sim::CorrectionApplyStatusV1::Replay);
  auto competing_correction=reverse;
  competing_correction.source_event_id=52;
  competing_correction.producer_sequence=3;
  competing_correction.correction_id=901;
  competing_correction.source_key.event_id=52;
  assert(corrected.prepare_correction(competing_correction).status()==
         trading_sim::CorrectionApplyStatusV1::IdempotencyConflict);
  auto old_revision=reverse;
  old_revision.source_event_id=53;
  old_revision.producer_sequence=4;
  old_revision.source_key.event_id=53;
  old_revision.predecessor_revision=1;
  old_revision.revision=2;
  assert(corrected.prepare_correction(old_revision).status()==
         trading_sim::CorrectionApplyStatusV1::OldRevision);

  trading_sim::PreallocatedRiskOmsV1 replaced(1,1,1,1,1,1,1,1);
  assert(replaced.preload_limit({1,10,99},8));
  assert(replaced.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(replaced.seal());
  assert(replaced.apply(replaced.prepare(command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  auto replace_fill=trade;
  replace_fill.source_key={1,70,7,42,41};
  assert(replaced.apply_trade(replaced.prepare_trade(replace_fill))==
         trading_sim::TradeApplyStatusV1::Applied);
  auto replace=reverse;
  replace.source_event_id=51;
  replace.correction_id=902;
  replace.kind=execution::CorrectionKindV2::Replace;
  replace.source_key={1,90,7,42,51};
  replace.replacement=contracts::ReplacementTradeV2{
      10,99,contracts::Side::Buy,901,1,3,90};
  auto over_authorized=replace;
  over_authorized.replacement->quantity_lots=5;
  assert(replaced.prepare_correction(over_authorized).status()==
         trading_sim::CorrectionApplyStatusV1::AuthorizedQuantityExceeded);
  assert(replaced.reserved_lots({1,10,99})==2);
  assert(replaced.hold_view(1,801)->lots==2);
  assert(replaced.order_view(1,901)->executed==2);
  assert(replaced.position_lots(1,10,99)==2);
  trading_sim::CorrectionApplyStatusV1 replace_result{};
  trace_durable_risk_owner_window("correction_owner",true);
  {
    runtime::HotPathIoScopeV1 io_scope;
    const auto prepared=replaced.prepare_correction(replace);
    if (std::getenv("GTRADER_TRACE_INJECT_RISK_IO")) {
      const int injected=::open("/dev/null",O_RDONLY|O_CLOEXEC);
      assert(injected>=0 && ::close(injected)==0);
    }
    replace_result=replaced.apply_correction(prepared);
  }
  trace_durable_risk_owner_window("correction_owner",false);
  assert(replace_result==trading_sim::CorrectionApplyStatusV1::Applied);
  assert(replaced.reserved_lots({1,10,99})==1);
  assert(replaced.hold_view(1,801)->lots==1);
  assert(replaced.order_view(1,901)->executed==3);
  assert(replaced.order_view(1,901)->external==1);
  assert(replaced.position_lots(1,10,99)==3);
  assert(replaced.apply_correction(replaced.prepare_correction(replace))==
         trading_sim::CorrectionApplyStatusV1::Replay);

  trading_sim::PreallocatedRiskOmsV1 cancelled_reverse(
      1,1,1,1,1,1,1,1);
  assert(cancelled_reverse.preload_limit({1,10,99},8));
  assert(cancelled_reverse.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(cancelled_reverse.seal());
  assert(cancelled_reverse.apply(cancelled_reverse.prepare(command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  auto cancelled_fill=trade;
  cancelled_fill.source_key={1,70,7,42,41};
  assert(cancelled_reverse.apply_trade(
      cancelled_reverse.prepare_trade(cancelled_fill))==
      trading_sim::TradeApplyStatusV1::Applied);
  assert(cancelled_reverse.begin_external_cancel(1,801,700)==
         trading_sim::CancelRequestStatusV1::Accepted);
  contracts::ExternalCancelConfirmedV1 confirmed_cancel{};
  confirmed_cancel.envelope={52,1,7,70,3,500,0,1};
  confirmed_cancel.venue_id=7;
  confirmed_cancel.venue_session_id=31;
  confirmed_cancel.cancel_ack_id=9001;
  confirmed_cancel.cancel_request_id=700;
  confirmed_cancel.account_id=10;
  confirmed_cancel.order_id=901;
  confirmed_cancel.order_revision=1;
  confirmed_cancel.reservation_id=801;
  confirmed_cancel.instrument_id=99;
  confirmed_cancel.side=contracts::Side::Buy;
  confirmed_cancel.cancelled_lots=2;
  assert(cancelled_reverse.apply_external_cancel(confirmed_cancel)==
         trading_sim::CancelApplyStatusV1::Applied);
  assert(cancelled_reverse.apply_correction(
      cancelled_reverse.prepare_correction(reverse))==
      trading_sim::CorrectionApplyStatusV1::Applied);
  assert(cancelled_reverse.reserved_lots({1,10,99})==4);
  assert(cancelled_reverse.hold_view(1,801)->cancelled_lots==4);
  assert(cancelled_reverse.order_view(1,901)->cancelled==4);
  assert(cancelled_reverse.position_lots(1,10,99)==0);
  std::atomic<trading_sim::CorrectionApplyStatusV1> off_thread_correction{};
  std::thread correction_outsider([&] {
    off_thread_correction.store(
        cancelled_reverse.prepare_correction(reverse).status());
  });
  correction_outsider.join();
  assert(off_thread_correction.load()==
         trading_sim::CorrectionApplyStatusV1::WrongThread);

  trading_sim::PreallocatedRiskOmsV1 cancelled(1,1,1,1,1,1,2,1);
  oms::ReservationLedger reference_oms;
  assert(reference_oms.add(
      {1,901,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
  assert(reference_oms.reserve_external(1,1,901,1,801,4)==oms::Status::Ok);
  assert(cancelled.preload_limit({1,10,99},4));
  assert(cancelled.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(cancelled.seal());
  assert(cancelled.apply(cancelled.prepare(command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  auto pending_fill=trade;
  pending_fill.report.envelope={49,1,7,70,2,500,0,1};
  pending_fill.report.execution_id=102;
  const auto before_cancel=cancelled.prepare_trade(pending_fill);
  assert(before_cancel.status()==trading_sim::TradeApplyStatusV1::Ready);
  assert(cancelled.begin_external_cancel(1,801,700)==
         trading_sim::CancelRequestStatusV1::Accepted);
  assert(cancelled.apply_trade(before_cancel)==
         trading_sim::TradeApplyStatusV1::StalePrepared);
  assert(cancelled.begin_external_cancel(1,801,700)==
         trading_sim::CancelRequestStatusV1::Replay);
  std::atomic<trading_sim::CancelRequestStatusV1> off_thread_cancel_request{};
  std::thread cancel_request_outsider([&] {
    off_thread_cancel_request.store(
        cancelled.begin_external_cancel(1,801,700));
  });
  cancel_request_outsider.join();
  assert(off_thread_cancel_request.load()==
         trading_sim::CancelRequestStatusV1::WrongThread);
  assert(reference_oms.request_cancel_external(700,1,801)==oms::Status::Ok);
  assert(cancelled.apply_trade(cancelled.prepare_trade(pending_fill))==
         trading_sim::TradeApplyStatusV1::Applied);
  assert(reference_oms.apply_external_fill(2,1,801,102,2,7,31)==
         oms::Status::Ok);
  contracts::ExternalCancelConfirmedV1 cancel_fact{};
  cancel_fact.envelope={50,1,7,70,3,500,0,1};
  cancel_fact.venue_id=7;
  cancel_fact.venue_session_id=31;
  cancel_fact.cancel_ack_id=9001;
  cancel_fact.cancel_request_id=700;
  cancel_fact.account_id=10;
  cancel_fact.order_id=901;
  cancel_fact.order_revision=1;
  cancel_fact.reservation_id=801;
  cancel_fact.instrument_id=99;
  cancel_fact.side=contracts::Side::Buy;
  cancel_fact.cancelled_lots=2;
  std::atomic<trading_sim::CancelApplyStatusV1> off_thread_cancel_apply{};
  std::thread cancel_apply_outsider([&] {
    off_thread_cancel_apply.store(cancelled.apply_external_cancel(cancel_fact));
  });
  cancel_apply_outsider.join();
  assert(off_thread_cancel_apply.load()==
         trading_sim::CancelApplyStatusV1::WrongThread);
  auto stale_cancel=cancel_fact;
  stale_cancel.cancelled_lots=3;
  assert(cancelled.apply_external_cancel(stale_cancel)==
         trading_sim::CancelApplyStatusV1::StaleResidual);
  assert(reference_oms.confirm_cancel_external_v2(702,stale_cancel)==
         oms::Status::StaleRevision);
  assert(cancelled.reserved_lots({1,10,99})==2);
  const auto allocations_before_cancel=allocation_count;
  trading_sim::CancelApplyStatusV1 cancel_result{};
  count_allocation=true;
  {
    runtime::HotPathIoScopeV1 io_scope;
    cancel_result=cancelled.apply_external_cancel(cancel_fact);
  }
  count_allocation=false;
  assert(allocation_count==allocations_before_cancel);
  assert(cancel_result==trading_sim::CancelApplyStatusV1::Applied);
  assert(reference_oms.confirm_cancel_external_v2(701,cancel_fact)==
         oms::Status::Ok);
  assert(cancelled.apply_external_cancel(cancel_fact)==
         trading_sim::CancelApplyStatusV1::Replay);
  assert(reference_oms.confirm_cancel_external_v2(701,cancel_fact)==
         oms::Status::Replay);
  assert(cancelled.reserved_lots({1,10,99})==2);
  assert(cancelled.order_view(1,901)->external==0);
  assert(cancelled.order_view(1,901)->cancelled==2);
  assert(cancelled.hold_view(1,801)->cancel_confirmed);

  auto late_fill=trade;
  late_fill.report.envelope={51,1,7,70,4,500,0,1};
  late_fill.report.execution_id=103;
  late_fill.report.quantity_lots=2;
  assert(cancelled.prepare_trade(late_fill).status()==
         trading_sim::TradeApplyStatusV1::Ready);
  assert(cancelled.apply_trade(cancelled.prepare_trade(late_fill))==
         trading_sim::TradeApplyStatusV1::Applied);
  assert(reference_oms.apply_external_fill(3,1,801,103,2,7,31)==
         oms::Status::Ok);
  assert(cancelled.reserved_lots({1,10,99})==0);
  assert(cancelled.order_view(1,901)->external==0);
  assert(cancelled.order_view(1,901)->cancelled==0);
  assert(cancelled.order_view(1,901)->executed==4);
  assert(cancelled.position_lots(1,10,99)==4);
  const auto oms_view=reference_oms.snapshot(1,901);
  assert(oms_view && oms_view->external==0 && oms_view->cancelled==0 &&
         oms_view->executed==4);
  auto cancel_conflict=cancel_fact;
  cancel_conflict.cancel_ack_id=9002;
  assert(cancelled.apply_external_cancel(cancel_conflict)==
         trading_sim::CancelApplyStatusV1::Conflict);
  assert(reference_oms.confirm_cancel_external_v2(703,cancel_conflict)==
         oms::Status::IdempotencyConflict);

  trading_sim::PreallocatedRiskOmsV1 multi_cancel(1,2,2,2,4,1,2,2);
  oms::ReservationLedger multi_reference;
  assert(multi_reference.add(
      {1,901,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
  assert(multi_reference.add(
      {1,902,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
  assert(multi_reference.reserve_external(10,1,901,1,801,4)==
         oms::Status::Ok);
  assert(multi_reference.reserve_external(11,1,902,1,802,4)==
         oms::Status::Ok);
  assert(multi_reference.request_cancel_external(700,1,801)==
         oms::Status::Ok);
  assert(multi_reference.request_cancel_external(701,1,802)==
         oms::Status::Ok);
  assert(multi_cancel.preload_limit({1,10,99},8));
  assert(multi_cancel.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(multi_cancel.preload_order(
      {1,902,1,10,7,99,4,contracts::Side::Buy}));
  assert(multi_cancel.seal());
  assert(multi_cancel.apply(multi_cancel.prepare(command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  auto second_command=command;
  second_command.risk_command_id=2;
  second_command.oms_command_id=12;
  second_command.intent.intent_id=101;
  second_command.order_id=902;
  second_command.reservation_id=802;
  assert(multi_cancel.apply(multi_cancel.prepare(second_command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  assert(multi_cancel.begin_external_cancel(1,801,700)==
         trading_sim::CancelRequestStatusV1::Accepted);
  assert(multi_cancel.begin_external_cancel(1,802,701)==
         trading_sim::CancelRequestStatusV1::Accepted);
  auto first_ack=cancel_fact;
  first_ack.envelope={60,1,7,70,1,500,0,1};
  first_ack.cancel_request_id=700;
  first_ack.order_id=901;
  first_ack.reservation_id=801;
  first_ack.cancelled_lots=4;
  assert(multi_cancel.apply_external_cancel(first_ack)==
         trading_sim::CancelApplyStatusV1::Applied);
  assert(multi_reference.confirm_cancel_external_v2(710,first_ack)==
         oms::Status::Ok);
  auto ack_reuse=first_ack;
  ack_reuse.envelope={61,1,7,70,2,501,0,1};
  ack_reuse.cancel_request_id=701;
  ack_reuse.order_id=902;
  ack_reuse.reservation_id=802;
  assert(multi_cancel.apply_external_cancel(ack_reuse)==
         trading_sim::CancelApplyStatusV1::Conflict);
  assert(multi_reference.confirm_cancel_external_v2(711,ack_reuse)==
         oms::Status::IdempotencyConflict);
  auto event_reuse=ack_reuse;
  event_reuse.cancel_ack_id=9002;
  event_reuse.envelope.event_id=60;
  assert(multi_cancel.apply_external_cancel(event_reuse)==
         trading_sim::CancelApplyStatusV1::Conflict);
  assert(multi_reference.confirm_cancel_external_v2(712,event_reuse)==
         oms::Status::IdempotencyConflict);
  assert(multi_cancel.reserved_lots({1,10,99})==8);
  assert(multi_cancel.order_view(1,901)->cancelled==4);
  assert(multi_cancel.order_view(1,902)->external==4);

  trading_sim::PreallocatedRiskOmsV1 one_execution(1,1,1,1,1,1,1,1);
  assert(one_execution.preload_limit({1,10,99},4));
  assert(one_execution.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(one_execution.seal());
  assert(one_execution.apply(one_execution.prepare(command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  assert(one_execution.apply_trade(one_execution.prepare_trade(trade))==
         trading_sim::TradeApplyStatusV1::Applied);
  assert(one_execution.prepare_trade(second_trade).status()==
         trading_sim::TradeApplyStatusV1::Backpressure);
  assert(one_execution.reserved_lots({1,10,99})==2);
  assert(one_execution.position_lots(1,10,99)==2);

  trading_sim::PreallocatedRiskOmsV1 overflow(1,2,2,2,2,1,2,1);
  assert(overflow.preload_limit({1,10,99},max));
  assert(overflow.preload_order(
      {1,901,1,10,7,99,max,contracts::Side::Buy}));
  assert(overflow.preload_order(
      {1,902,1,10,7,99,1,contracts::Side::Buy}));
  assert(overflow.seal());
  auto max_command=command;
  max_command.intent.open_quantity_lots=
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  auto one_command=command;
  one_command.risk_command_id=2;
  one_command.oms_command_id=12;
  one_command.intent.intent_id=101;
  one_command.intent.open_quantity_lots=1;
  one_command.order_id=902;
  one_command.reservation_id=802;
  assert(overflow.apply(overflow.prepare(max_command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  assert(overflow.apply(overflow.prepare(one_command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  auto max_trade=trade;
  max_trade.report.quantity_lots=max_command.intent.open_quantity_lots;
  auto one_trade=second_trade;
  one_trade.report.order_id=902;
  one_trade.report.quantity_lots=1;
  one_trade.risk_token=2;
  one_trade.reservation_id=802;
  assert(overflow.apply_trade(overflow.prepare_trade(max_trade))==
         trading_sim::TradeApplyStatusV1::Applied);
  assert(overflow.position_lots(1,10,99)==
         std::numeric_limits<std::int64_t>::max());
  assert(overflow.prepare_trade(one_trade).status()==
         trading_sim::TradeApplyStatusV1::ArithmeticOverflow);
  assert(overflow.reserved_lots({1,10,99})==1);
  assert(overflow.hold_view(1,802)->lots==1);
  assert(overflow.order_view(1,902)->executed==0);

  trading_sim::PreallocatedRiskOmsV1 sells(1,1,1,1,1,1,2,1);
  assert(sells.preload_limit({1,10,99},4));
  assert(sells.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Sell}));
  assert(sells.seal());
  auto sell_command=command;
  sell_command.intent.side=contracts::Side::Sell;
  assert(sells.apply(sells.prepare(sell_command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  auto sell_trade=trade;
  sell_trade.report.side=contracts::Side::Sell;
  auto next_sell=sell_trade;
  next_sell.report.execution_id=102;
  next_sell.report.envelope.event_id=42;
  next_sell.report.envelope.producer_sequence=2;
  const auto stale_sell=sells.prepare_trade(next_sell);
  assert(stale_sell.status()==trading_sim::TradeApplyStatusV1::Ready);
  assert(sells.apply_trade(sells.prepare_trade(sell_trade))==
         trading_sim::TradeApplyStatusV1::Applied);
  assert(sells.position_lots(1,10,99)==-2);
  assert(sells.apply_trade(stale_sell)==
         trading_sim::TradeApplyStatusV1::StalePrepared);
  assert(sells.position_lots(1,10,99)==-2);

  trading_sim::PreallocatedRiskOmsV1 position_full(2,2,2,2,2,1,2,1);
  assert(position_full.preload_limit({1,10,99},4));
  assert(position_full.preload_limit({1,10,100},4));
  assert(position_full.preload_order(
      {1,901,1,10,7,99,4,contracts::Side::Buy}));
  assert(position_full.preload_order(
      {1,902,1,10,7,100,4,contracts::Side::Buy}));
  assert(position_full.seal());
  auto other_command=command;
  other_command.risk_command_id=2;
  other_command.oms_command_id=12;
  other_command.intent.intent_id=101;
  other_command.intent.instrument_id=100;
  other_command.order_id=902;
  other_command.reservation_id=802;
  assert(position_full.apply(position_full.prepare(command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  assert(position_full.apply(position_full.prepare(other_command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  auto other_trade=trade;
  other_trade.report.envelope.event_id=42;
  other_trade.report.envelope.producer_sequence=2;
  other_trade.report.envelope.correlation_id=501;
  other_trade.report.execution_id=102;
  other_trade.report.order_id=902;
  other_trade.report.instrument_id=100;
  other_trade.route_plan_id=501;
  other_trade.risk_token=2;
  other_trade.reservation_id=802;
  assert(position_full.apply_trade(position_full.prepare_trade(trade))==
         trading_sim::TradeApplyStatusV1::Applied);
  assert(position_full.prepare_trade(other_trade).status()==
         trading_sim::TradeApplyStatusV1::Backpressure);
  assert(position_full.reserved_lots({1,10,100})==4);
  assert(position_full.hold_view(1,802)->lots==4);

  trading_sim::PreallocatedRiskOmsV1 underflow(1,2,2,2,2,1,2,1);
  assert(underflow.preload_limit({1,10,99},max));
  assert(underflow.preload_order(
      {1,901,1,10,7,99,max,contracts::Side::Sell}));
  assert(underflow.preload_order(
      {1,902,1,10,7,99,2,contracts::Side::Sell}));
  assert(underflow.seal());
  auto max_sell_command=max_command;
  max_sell_command.intent.side=contracts::Side::Sell;
  auto two_sell_command=one_command;
  two_sell_command.intent.side=contracts::Side::Sell;
  two_sell_command.intent.open_quantity_lots=2;
  assert(underflow.apply(underflow.prepare(max_sell_command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  assert(underflow.apply(underflow.prepare(two_sell_command)).status==
         trading_sim::RiskOmsStatusV1::Applied);
  auto max_sell_trade=max_trade;
  max_sell_trade.report.side=contracts::Side::Sell;
  auto two_sell_trade=one_trade;
  two_sell_trade.report.side=contracts::Side::Sell;
  two_sell_trade.report.quantity_lots=2;
  two_sell_trade.report.envelope.correlation_id=501;
  two_sell_trade.route_plan_id=501;
  assert(underflow.apply_trade(underflow.prepare_trade(max_sell_trade))==
         trading_sim::TradeApplyStatusV1::Applied);
  assert(underflow.position_lots(1,10,99)==
         -std::numeric_limits<std::int64_t>::max());
  assert(underflow.prepare_trade(two_sell_trade).status()==
         trading_sim::TradeApplyStatusV1::ArithmeticOverflow);
  assert(underflow.reserved_lots({1,10,99})==2);
  assert(underflow.hold_view(1,802)->lots==2);
}

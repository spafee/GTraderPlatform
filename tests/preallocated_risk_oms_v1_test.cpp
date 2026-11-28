#include <gtrader/trading_sim/preallocated_risk_oms_v1.hpp>
#include <gtrader/runtime/in_memory_partition_executor_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <atomic>
#include <cstdlib>
#include <limits>
#include <new>
#include <thread>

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
}

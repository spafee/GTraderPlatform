#include <gtrader/trading_sim/commit_gate_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/in_memory_partition_executor_v1.hpp>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <new>
#include <thread>
#include <unistd.h>

using namespace gtrader;
using namespace gtrader::trading_sim;

namespace {
thread_local bool count_allocation{};
thread_local std::size_t allocation_count{};
struct FakeJournal {
  Grc1IdentityV1 identity{};
  Grc1FileIdentityV1 file_identity{};
  Grc1SubmitStatusV1 submit_status{Grc1SubmitStatusV1::Accepted};
  std::optional<Grc1AckV1> ack;
  std::optional<Grc1WorkerErrorV1> error;
  Grc1RecordV1 submitted{};
  unsigned submit_count{};
  unsigned published_count{};
  runtime::GuardedStoragePortV1* storage{};
  bool storage_allowed{};
};
Grc1WorkerPortV1 fake_port(FakeJournal& fake) noexcept {
  return {
      &fake,
      [](void* context) noexcept {
        return static_cast<FakeJournal*>(context)->identity;
      },
      [](void* context) noexcept {
        return static_cast<FakeJournal*>(context)->file_identity;
      },
      [](void*) noexcept -> std::span<const Grc1RecoveryEntryV1> {
        return {};
      },
      [](void* context,const Grc1RecordV1& record) noexcept {
        auto& state=*static_cast<FakeJournal*>(context);
        state.submitted=record;
        ++state.submit_count;
        if (state.storage) state.storage_allowed=state.storage->try_perform();
        return state.submit_status==Grc1SubmitStatusV1::Accepted ?
            Grc1ReserveStatusV1::Reserved :
            Grc1ReserveStatusV1::Backpressure;
      },
      [](void* context) noexcept {
        auto& state=*static_cast<FakeJournal*>(context);
        ++state.published_count;
        if (state.storage)
          state.storage_allowed=state.storage_allowed ||
              state.storage->try_perform();
      },
      [](void* context) noexcept -> std::optional<Grc1AckV1> {
        auto& state=*static_cast<FakeJournal*>(context);
        auto result=state.ack;
        state.ack.reset();
        return result;
      },
      [](void* context) noexcept -> std::optional<Grc1WorkerErrorV1> {
        auto& state=*static_cast<FakeJournal*>(context);
        auto result=state.error;
        state.error.reset();
        return result;
      },
      [](void*) noexcept { return true;
      }};
}
}
void* operator new(std::size_t size) {
  if (count_allocation) ++allocation_count;
  if (void* value=std::malloc(size)) return value;
  throw std::bad_alloc();
}
void operator delete(void* value) noexcept { std::free(value); }
void operator delete(void* value,std::size_t) noexcept { std::free(value); }

int main() {
  PreallocatedRiskOmsV1 state(1,1,2,2,4);
  assert(state.preload_limit({1,10,99},10));
  assert(state.preload_order({1,901,1,10,7,99,8,contracts::Side::Buy}));
  assert(state.seal());
  const auto fingerprint=state.preload_fingerprint(7,11);
  assert(fingerprint);
  char directory[]="/tmp/gtrader-commit-gate-XXXXXX";
  assert(::mkdtemp(directory));
  const auto path=std::filesystem::path(directory)/"commands.grc1";
  std::atomic<bool> paused{true};
  Grc1WorkerHooksV1 hooks;
  hooks.pause_before_pop=&paused;
  AsyncRiskOmsJournalWorkerV1 worker(
      path,{7,11,*fingerprint},2,2,4,hooks);
  assert(worker.start()==Grc1WorkerStartStatusV1::Ready);
  assert(worker.bind_owner());
  CommitGateV1 gate(state,make_grc1_worker_port(worker),7,11);
  assert(gate.initialize()==CommitGateInitStatusV1::Ready);
  const RiskOmsCommandV1 command{
      1,11,{100,1,10,3,7,99,contracts::Side::Buy,100,4,0},901,1,801};
  count_allocation=true;
  const auto reserved=gate.prepare_submission(command);
  count_allocation=false;
  assert(reserved==CommitGatePrepareStatusV1::Ready &&
         std::filesystem::file_size(path)==0 &&
         worker.pending_requests()==0 && allocation_count==0);
  count_allocation=true;
  gate.publish_prepared();
  count_allocation=false;
  assert(worker.pending_requests()==1);
  assert(state.reserved_lots({1,10,99})==0);
  count_allocation=true;
  const auto before_ack=gate.poll();
  count_allocation=false;
  assert(before_ack.status==CommitGatePollStatusV1::Pending &&
         allocation_count==0);
  assert(gate.submit(command).status==CommitGateSubmitStatusV1::Busy);
  paused.store(false,std::memory_order_release);
  CommitGatePollResultV1 result;
  const auto deadline=std::chrono::steady_clock::now()+
      std::chrono::seconds(5);
  do {
    count_allocation=true;
    result=gate.poll();
    count_allocation=false;
    if (result.status!=CommitGatePollStatusV1::Pending) break;
    std::this_thread::yield();
  } while (std::chrono::steady_clock::now()<deadline);
  assert(result.status==CommitGatePollStatusV1::BusinessApplied &&
         result.business.status==RiskOmsStatusV1::Applied &&
         result.cut && result.cut->ack().sequence==1 &&
         result.cut->ack().byte_cut==188 &&
         result.cut->admission().token==1 &&
         result.cut->hold().lots==4 &&
         state.reserved_lots({1,10,99})==4 && allocation_count==0);
  const auto good_ack=result.cut->ack();
  assert(gate.poll().status==CommitGatePollStatusV1::Idle);
  CommitGateSubmitResultV1 outsider_submit;
  std::atomic<CommitGatePollStatusV1> outsider_poll{};
  std::thread outsider([&] {
    outsider_submit=gate.submit(command);
    outsider_poll.store(gate.poll().status);
  });
  outsider.join();
  assert(outsider_submit.status==CommitGateSubmitStatusV1::WrongThread &&
         outsider_submit.prepared_status==RiskOmsStatusV1::WrongThread &&
         outsider_poll.load()==CommitGatePollStatusV1::WrongThread);
  assert(gate.submit(command).status==CommitGateSubmitStatusV1::Replay);
  auto conflicting=command;
  conflicting.oms_command_id=12;
  assert(gate.submit(conflicting).status==
         CommitGateSubmitStatusV1::Unrecordable);
  worker.stop();
  PreallocatedRiskOmsV1 replay_state(1,1,2,2,4);
  assert(replay_state.preload_limit({1,10,99},10));
  assert(replay_state.preload_order(
      {1,901,1,10,7,99,8,contracts::Side::Buy}));
  assert(replay_state.seal());
  AsyncRiskOmsJournalWorkerV1 replay_worker(
      path,{7,11,*fingerprint},2,2,4);
  assert(replay_worker.start()==Grc1WorkerStartStatusV1::Ready);
  assert(replay_worker.bind_owner());
  CommitGateV1 replay_gate(
      replay_state,make_grc1_worker_port(replay_worker),7,11);
  assert(replay_gate.initialize()==CommitGateInitStatusV1::Ready);
  count_allocation=true;
  const auto replay_receipt=replay_gate.replayed_receipt(1);
  count_allocation=false;
  assert(replay_receipt &&
         replay_receipt->ack().sequence==1 &&
         replay_receipt->command().risk_command_id==
             command.risk_command_id &&
         replay_receipt->admission().token==1 &&
         replay_receipt->hold().order==command.order_id &&
         allocation_count==0);
  assert(!replay_gate.replayed_receipt(2));
  std::atomic<bool> wrong_thread_receipt{false};
  std::thread receipt_outsider([&] {
    wrong_thread_receipt.store(
        replay_gate.replayed_receipt(1).has_value());
  });
  receipt_outsider.join();
  assert(!wrong_thread_receipt.load());
  assert(replay_state.reserved_lots({1,10,99})==4 &&
         replay_gate.poll().status==CommitGatePollStatusV1::Idle &&
         replay_gate.submit(command).status==CommitGateSubmitStatusV1::Replay);
  PreallocatedRiskOmsV1 wrong_config(1,1,2,2,4);
  assert(wrong_config.preload_limit({1,10,99},11));
  assert(wrong_config.preload_order(
      {1,901,1,10,7,99,8,contracts::Side::Buy}));
  assert(wrong_config.seal());
  CommitGateV1 wrong_gate(
      wrong_config,make_grc1_worker_port(replay_worker),7,11);
  assert(wrong_gate.initialize()==CommitGateInitStatusV1::ConfigMismatch &&
         wrong_gate.faulted());
  assert(!wrong_gate.replayed_receipt(1));
  replay_worker.stop();
  std::filesystem::remove(path);
  {
    PreallocatedRiskOmsV1 fill_state(1,1,2,2,4,1,2,1);
    assert(fill_state.preload_limit({1,10,99},10));
    assert(fill_state.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(fill_state.seal());
    const auto fill_fingerprint=fill_state.preload_fingerprint(7,11);
    assert(fill_fingerprint && *fill_fingerprint!=*fingerprint);
    const auto fill_path=std::filesystem::path(directory)/"fill.grc1";
    std::atomic<bool> fill_paused{true};
    Grc1WorkerHooksV1 fill_hooks;
    fill_hooks.pause_before_pop=&fill_paused;
    AsyncRiskOmsJournalWorkerV1 fill_worker(
        fill_path,{7,11,*fill_fingerprint},2,2,4,fill_hooks);
    assert(fill_worker.start()==Grc1WorkerStartStatusV1::Ready);
    assert(fill_worker.bind_owner());
    CommitGateV1 fill_gate(
        fill_state,make_grc1_worker_port(fill_worker),7,11);
    assert(fill_gate.initialize()==CommitGateInitStatusV1::Ready);
    assert(fill_gate.quiescent());
    BoundTradeV1 fill_trade{};
    fill_trade.report.envelope={41,1,7,70,1,500,0,1};
    fill_trade.report.execution_id=101;
    fill_trade.report.order_id=901;
    fill_trade.report.order_revision=1;
    fill_trade.report.account_id=10;
    fill_trade.report.venue_session_id=31;
    fill_trade.report.venue_id=7;
    fill_trade.report.instrument_id=99;
    fill_trade.report.side=contracts::Side::Buy;
    fill_trade.report.quantity_lots=2;
    fill_trade.report.price_ticks=100;
    fill_trade.route_plan_id=500;
    fill_trade.expected_venue_session_id=31;
    fill_trade.risk_token=1;
    fill_trade.reservation_id=801;
    assert(fill_gate.submit(command).status==
           CommitGateSubmitStatusV1::TransportAccepted);
    assert(!fill_gate.quiescent());
    assert(fill_state.prepare_trade(fill_trade).status()==
           TradeApplyStatusV1::Grc1Pending);
    fill_paused.store(false,std::memory_order_release);
    CommitGatePollResultV1 fill_result;
    const auto fill_deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    do {
      fill_result=fill_gate.poll();
      if (fill_result.status!=CommitGatePollStatusV1::Pending) break;
      std::this_thread::yield();
    } while (std::chrono::steady_clock::now()<fill_deadline);
    assert(fill_result.status==CommitGatePollStatusV1::BusinessApplied);
    assert(fill_result.cut && fill_gate.quiescent() &&
           fill_gate.operational_for(*fill_result.cut));
    auto later=command;
    later.risk_command_id=2;
    later.oms_command_id=12;
    later.intent.intent_id=101;
    later.reservation_id=802;
    const auto prepared_fill=fill_state.prepare_trade(fill_trade);
    assert(prepared_fill.status()==TradeApplyStatusV1::Ready);
    assert(fill_gate.prepare_submission(later)==
           CommitGatePrepareStatusV1::Ready);
    assert(!fill_gate.quiescent());
    assert(!fill_gate.freeze_for_causal());
    assert(fill_state.apply_trade(prepared_fill)==
           TradeApplyStatusV1::Grc1Pending);
    // Neither a request nor a verified external response may invalidate
    // the prepared command while the storage acknowledgement is pending.
    assert(fill_state.begin_external_cancel(1,801,911)==CancelRequestStatusV1::Backpressure);
    const contracts::ExternalCancelConfirmedV1 concurrent{
        {43,1,7,70,2,500,911,1},7,31,10,911,10,901,1,801,99,contracts::Side::Buy,4};
    assert(fill_state.apply_external_cancel_credential(concurrent)==CancelApplyStatusV1::Backpressure);
    assert(fill_state.reserved_lots({1,10,99})==4);
    fill_gate.publish_prepared();
    const auto second_deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    do {
      fill_result=fill_gate.poll();
      if (fill_result.status!=CommitGatePollStatusV1::Pending) break;
      std::this_thread::yield();
    } while (std::chrono::steady_clock::now()<second_deadline);
    assert(fill_result.status==CommitGatePollStatusV1::BusinessApplied);
    assert(fill_gate.quiescent());
    assert(fill_result.cut);
    auto claim=fill_gate.try_route_claim(*fill_result.cut);
    assert(claim && !fill_gate.freeze_for_causal());
    claim.reset();
    auto unused=later;
    unused.risk_command_id=3;
    unused.oms_command_id=13;
    unused.intent.intent_id=102;
    unused.reservation_id=803;
    const auto before_freeze=fill_state.prepare(unused);
    const auto predecessor=fill_gate.freeze_for_causal();
    assert(fill_state.apply(before_freeze).status==RiskOmsStatusV1::StalePrepared);
    assert(predecessor && predecessor->sequence==2 &&
           predecessor->byte_size==376 &&
           predecessor->file.device==fill_result.cut->ack().device &&
           predecessor->file.inode==fill_result.cut->ack().inode &&
           predecessor->prefix_crc32==fill_result.cut->ack().prefix_crc);
    assert(fill_gate.freeze_for_causal()==predecessor);
    assert(!fill_gate.try_route_claim(*fill_result.cut));
    assert(fill_state.apply_trade(fill_state.prepare_trade(fill_trade))==
           TradeApplyStatusV1::Applied);
    assert(!fill_gate.operational_for(*fill_result.cut));
    const auto denied=fill_gate.submit(later);
    assert(denied.status==CommitGateSubmitStatusV1::Unrecordable &&
           denied.prepared_status==RiskOmsStatusV1::CausalCutRequired &&
           fill_worker.pending_requests()==0);
    fill_worker.stop();
    std::filesystem::remove(fill_path);
  }
  for (int variant=0;variant<2;++variant) {
    const auto bad_path=std::filesystem::path(directory)/
        (variant ? "bad-token.grc1" : "bad-status.grc1");
    Grc1RecordV1 bad_record{
        {7,11,*fingerprint},1,command,
        variant ? RiskOmsStatusV1::Ready : RiskOmsStatusV1::Invalid,
        variant ? 2ULL : 0ULL};
    const auto frame=encode_grc1(bad_record);
    assert(frame);
    {
      std::ofstream output(bad_path,std::ios::binary);
      output.write(reinterpret_cast<const char*>(frame->data()),
                   static_cast<std::streamsize>(frame->size()));
    }
    PreallocatedRiskOmsV1 bad_state(1,1,2,2,4);
    assert(bad_state.preload_limit({1,10,99},10));
    assert(bad_state.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(bad_state.seal());
    AsyncRiskOmsJournalWorkerV1 bad_worker(
        bad_path,{7,11,*fingerprint},2,2,4);
    assert(bad_worker.start()==Grc1WorkerStartStatusV1::Ready);
    assert(bad_worker.bind_owner());
    CommitGateV1 bad_gate(
        bad_state,make_grc1_worker_port(bad_worker),7,11);
    assert(bad_gate.initialize()==CommitGateInitStatusV1::ReplayMismatch &&
           bad_gate.faulted() && bad_state.reserved_lots({1,10,99})==0);
    bad_worker.stop();
    std::filesystem::remove(bad_path);
  }
  for (int variant=0;variant<8;++variant) {
    PreallocatedRiskOmsV1 state_for_bad_ack(1,1,2,2,4);
    assert(state_for_bad_ack.preload_limit({1,10,99},10));
    assert(state_for_bad_ack.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(state_for_bad_ack.seal());
    FakeJournal fake;
    fake.identity={7,11,*fingerprint};
    fake.file_identity={good_ack.device,good_ack.inode};
    CommitGateV1 bad_ack_gate(state_for_bad_ack,fake_port(fake),7,11);
    assert(bad_ack_gate.initialize()==CommitGateInitStatusV1::Ready);
    assert(bad_ack_gate.submit(command).status==
           CommitGateSubmitStatusV1::TransportAccepted);
    auto wrong=good_ack;
    switch (variant) {
      case 0: ++wrong.identity.epoch; break;
      case 1: ++wrong.sequence; break;
      case 2: wrong.prepared_status=RiskOmsStatusV1::Invalid; break;
      case 3: ++wrong.prospective_token; break;
      case 4: ++wrong.frame_crc; break;
      case 5: ++wrong.prefix_crc; break;
      case 6: ++wrong.byte_cut; break;
      default: ++wrong.device; break;
    }
    fake.ack=wrong;
    const auto rejected=bad_ack_gate.poll();
    assert(rejected.status==CommitGatePollStatusV1::Faulted &&
           !rejected.cut && bad_ack_gate.faulted() &&
           state_for_bad_ack.reserved_lots({1,10,99})==0);
  }
  {
    PreallocatedRiskOmsV1 state_for_error(1,1,2,2,4);
    assert(state_for_error.preload_limit({1,10,99},10));
    assert(state_for_error.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(state_for_error.seal());
    FakeJournal fake;
    fake.identity={7,11,*fingerprint};
    fake.file_identity={good_ack.device,good_ack.inode};
    CommitGateV1 error_gate(state_for_error,fake_port(fake),7,11);
    assert(error_gate.initialize()==CommitGateInitStatusV1::Ready);
    assert(error_gate.submit(command).status==
           CommitGateSubmitStatusV1::TransportAccepted);
    fake.error=Grc1WorkerErrorV1{1,Grc1WorkerErrorStatusV1::IoError};
    const auto failed=error_gate.poll();
    assert(failed.status==CommitGatePollStatusV1::Faulted &&
           !failed.cut && state_for_error.reserved_lots({1,10,99})==0);
  }
  {
    PreallocatedRiskOmsV1 preapplied(1,1,2,2,4);
    assert(preapplied.preload_limit({1,10,99},10));
    assert(preapplied.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(preapplied.seal());
    assert(preapplied.apply(preapplied.prepare(command)).status==
           RiskOmsStatusV1::Applied);
    FakeJournal fake;
    fake.identity={7,11,*fingerprint};
    fake.file_identity={good_ack.device,good_ack.inode};
    CommitGateV1 unsafe(preapplied,fake_port(fake),7,11);
    assert(unsafe.initialize()==CommitGateInitStatusV1::StateNotPristine &&
           unsafe.faulted());
  }
  {
    PreallocatedRiskOmsV1 state_for_early_ack(1,1,2,2,4);
    assert(state_for_early_ack.preload_limit({1,10,99},10));
    assert(state_for_early_ack.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(state_for_early_ack.seal());
    FakeJournal fake;
    fake.identity={7,11,*fingerprint};
    fake.file_identity={good_ack.device,good_ack.inode};
    CommitGateV1 early_gate(state_for_early_ack,fake_port(fake),7,11);
    assert(early_gate.initialize()==CommitGateInitStatusV1::Ready);
    assert(early_gate.prepare_submission(command)==
           CommitGatePrepareStatusV1::Ready);
    fake.ack=good_ack;
    const auto failed=early_gate.poll();
    assert(failed.status==CommitGatePollStatusV1::Faulted &&
           !failed.cut && fake.published_count==0 &&
           state_for_early_ack.reserved_lots({1,10,99})==0);
  }
  {
    PreallocatedRiskOmsV1 state_for_pressure(1,1,2,2,4);
    assert(state_for_pressure.preload_limit({1,10,99},10));
    assert(state_for_pressure.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(state_for_pressure.seal());
    FakeJournal fake;
    fake.identity={7,11,*fingerprint};
    fake.file_identity={good_ack.device,good_ack.inode};
    fake.submit_status=Grc1SubmitStatusV1::Backpressure;
    CommitGateV1 pressure_gate(state_for_pressure,fake_port(fake),7,11);
    assert(pressure_gate.initialize()==CommitGateInitStatusV1::Ready);
    assert(pressure_gate.submit(command).status==
           CommitGateSubmitStatusV1::Backpressure);
    assert(state_for_pressure.reserved_lots({1,10,99})==0 &&
           pressure_gate.poll().status==CommitGatePollStatusV1::Idle);
    fake.submit_status=Grc1SubmitStatusV1::Accepted;
    assert(pressure_gate.submit(command).status==
           CommitGateSubmitStatusV1::TransportAccepted);
    assert(pressure_gate.poll().status==CommitGatePollStatusV1::Pending &&
           state_for_pressure.reserved_lots({1,10,99})==0);
  }
  {
    PreallocatedRiskOmsV1 state_for_guard(1,1,2,2,4);
    assert(state_for_guard.preload_limit({1,10,99},10));
    assert(state_for_guard.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(state_for_guard.seal());
    std::atomic<unsigned> storage_calls{};
    runtime::GuardedStoragePortV1 guarded(
        &storage_calls,[](void* context) noexcept {
          static_cast<std::atomic<unsigned>*>(context)->fetch_add(1);
          return true;
        });
    FakeJournal fake;
    fake.identity={7,11,*fingerprint};
    fake.file_identity={good_ack.device,good_ack.inode};
    fake.storage=&guarded;
    CommitGateV1 guard_gate(state_for_guard,fake_port(fake),7,11);
    assert(guard_gate.initialize()==CommitGateInitStatusV1::Ready);
    assert(guard_gate.submit(command).status==
           CommitGateSubmitStatusV1::TransportAccepted);
    assert(guarded.denied_attempts()==2 && storage_calls.load()==0 &&
           !fake.storage_allowed);
  }
  {
    PreallocatedRiskOmsV1 state_for_stale(1,1,2,2,4);
    assert(state_for_stale.preload_limit({1,10,99},10));
    assert(state_for_stale.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(state_for_stale.seal());
    FakeJournal fake;
    fake.identity={7,11,*fingerprint};
    fake.file_identity={good_ack.device,good_ack.inode};
    CommitGateV1 stale_gate(state_for_stale,fake_port(fake),7,11);
    assert(stale_gate.initialize()==CommitGateInitStatusV1::Ready);
    assert(stale_gate.submit(command).status==
           CommitGateSubmitStatusV1::TransportAccepted);
    auto outside=command;
    outside.risk_command_id=2;
    outside.oms_command_id=12;
    outside.intent.intent_id=101;
    outside.intent.open_quantity_lots=1;
    outside.reservation_id=802;
    assert(state_for_stale.apply(state_for_stale.prepare(outside)).status==
           RiskOmsStatusV1::Applied);
    fake.ack=good_ack;
    const auto failed=stale_gate.poll();
    assert(failed.status==CommitGatePollStatusV1::Faulted && !failed.cut &&
           state_for_stale.reserved_lots({1,10,99})==1);
  }
  const auto rejection_path=std::filesystem::path(directory)/"rejected.grc1";
  {
    PreallocatedRiskOmsV1 reject_state(1,1,2,2,4);
    assert(reject_state.preload_limit({1,10,99},10));
    assert(reject_state.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(reject_state.seal());
    AsyncRiskOmsJournalWorkerV1 reject_worker(
        rejection_path,{7,11,*fingerprint},2,2,4);
    assert(reject_worker.start()==Grc1WorkerStartStatusV1::Ready);
    assert(reject_worker.bind_owner());
    CommitGateV1 reject_gate(
        reject_state,make_grc1_worker_port(reject_worker),7,11);
    assert(reject_gate.initialize()==CommitGateInitStatusV1::Ready);
    auto too_large=command;
    too_large.intent.open_quantity_lots=11;
    const auto refused=reject_gate.submit(too_large);
    assert(refused.status==CommitGateSubmitStatusV1::TransportAccepted &&
           refused.prepared_status==RiskOmsStatusV1::LimitExceeded);
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    CommitGatePollResultV1 outcome;
    while ((outcome=reject_gate.poll()).status==CommitGatePollStatusV1::Pending &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(outcome.status==CommitGatePollStatusV1::BusinessApplied &&
           outcome.business.status==RiskOmsStatusV1::LimitExceeded &&
           !outcome.cut && reject_state.reserved_lots({1,10,99})==0);
    const auto replay_rejection=reject_gate.submit(too_large);
    assert(replay_rejection.status==CommitGateSubmitStatusV1::Unrecordable &&
           replay_rejection.prepared_status==RiskOmsStatusV1::LimitExceeded);
    auto invalid_side=command;
    invalid_side.risk_command_id=2;
    invalid_side.oms_command_id=12;
    invalid_side.intent.intent_id=101;
    invalid_side.intent.side=static_cast<contracts::Side>(99);
    invalid_side.reservation_id=802;
    const auto invalid=reject_gate.submit(invalid_side);
    assert(invalid.status==CommitGateSubmitStatusV1::TransportAccepted &&
           invalid.prepared_status==RiskOmsStatusV1::Invalid);
    const auto second_deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    while ((outcome=reject_gate.poll()).status==CommitGatePollStatusV1::Pending &&
           std::chrono::steady_clock::now()<second_deadline)
      std::this_thread::yield();
    assert(outcome.status==CommitGatePollStatusV1::BusinessApplied &&
           outcome.business.status==RiskOmsStatusV1::Invalid &&
           !outcome.cut && reject_state.reserved_lots({1,10,99})==0);
    reject_worker.stop();
  }
  {
    PreallocatedRiskOmsV1 replay_reject_state(1,1,2,2,4);
    assert(replay_reject_state.preload_limit({1,10,99},10));
    assert(replay_reject_state.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(replay_reject_state.seal());
    AsyncRiskOmsJournalWorkerV1 replay_reject_worker(
        rejection_path,{7,11,*fingerprint},2,2,4);
    assert(replay_reject_worker.start()==Grc1WorkerStartStatusV1::Ready);
    assert(replay_reject_worker.bind_owner());
    CommitGateV1 replay_reject_gate(replay_reject_state,
        make_grc1_worker_port(replay_reject_worker),7,11);
    assert(replay_reject_gate.initialize()==CommitGateInitStatusV1::Ready);
    assert(!replay_reject_gate.replayed_receipt(1) &&
           !replay_reject_gate.replayed_receipt(2));
    replay_reject_worker.stop();
  }
  std::filesystem::remove(rejection_path);
  const auto partition_path=std::filesystem::path(directory)/"partition.grc1";
  {
    PreallocatedRiskOmsV1 partition_state(1,1,2,2,4);
    assert(partition_state.preload_limit({1,10,99},10));
    assert(partition_state.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(partition_state.seal());
    std::atomic<bool> pause_partition_worker{true};
    Grc1WorkerHooksV1 partition_hooks;
    partition_hooks.pause_before_pop=&pause_partition_worker;
    AsyncRiskOmsJournalWorkerV1 partition_worker(
        partition_path,{7,11,*fingerprint},2,2,4,partition_hooks);
    assert(partition_worker.start()==Grc1WorkerStartStatusV1::Ready);
    assert(partition_worker.bind_owner());
    CommitGateV1 partition_gate(
        partition_state,make_grc1_worker_port(partition_worker),7,11);
    assert(partition_gate.initialize()==CommitGateInitStatusV1::Ready);
    runtime::InMemoryPartitionExecutorV1 executor(1,7,9,1,2);
    assert(executor.bind_producer() && executor.bind_owner());
    const runtime::EventEnvelopeV1 event1{1,1,7,9,1,0,0,1};
    const runtime::EventEnvelopeV1 event2{2,1,7,9,2,0,0,1};
    assert(executor.try_submit(event1)==runtime::PartitionSubmitStatusV1::Accepted);
    assert(executor.try_submit(event2)==runtime::PartitionSubmitStatusV1::Accepted);
    struct PartitionContext {
      CommitGateV1* gate;
      RiskOmsCommandV1 first,second;
    } context{&partition_gate,command,command};
    context.second.risk_command_id=2;
    context.second.oms_command_id=12;
    context.second.intent.intent_id=101;
    context.second.intent.open_quantity_lots=1;
    context.second.reservation_id=802;
    runtime::PartitionTransitionV2 transition{
        &context,
        [](void* raw,const runtime::EventEnvelopeV1& event) noexcept {
          auto& value=*static_cast<PartitionContext*>(raw);
          const auto status=value.gate->prepare_submission(
              event.event_id==1 ? value.first : value.second);
          if (status==CommitGatePrepareStatusV1::Ready)
            return runtime::PartitionPrepareStatusV2::Ready;
          if (status==CommitGatePrepareStatusV1::RetryLater)
            return runtime::PartitionPrepareStatusV2::RetryLater;
          return runtime::PartitionPrepareStatusV2::Fatal;
        },
        [](void* raw,const runtime::EventEnvelopeV1&) noexcept {
          static_cast<PartitionContext*>(raw)->gate->publish_prepared();
        }};
    assert(executor.drain_one_v2(transition)==
           runtime::PartitionDrainStatusV1::Drained);
    assert(partition_gate.poll().status==CommitGatePollStatusV1::Pending &&
           partition_state.reserved_lots({1,10,99})==0);
    assert(executor.drain_one_v2(transition)==
           runtime::PartitionDrainStatusV1::Backpressure);
    assert(executor.pending()==1 && !executor.faulted());
    pause_partition_worker.store(false,std::memory_order_release);
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    CommitGatePollResultV1 outcome;
    do {
      outcome=partition_gate.poll();
      if (outcome.status!=CommitGatePollStatusV1::Pending) break;
      std::this_thread::yield();
    } while (std::chrono::steady_clock::now()<deadline);
    assert(outcome.status==CommitGatePollStatusV1::BusinessApplied &&
           outcome.cut && partition_state.reserved_lots({1,10,99})==4);
    assert(executor.drain_one_v2(transition)==
           runtime::PartitionDrainStatusV1::Drained);
    const auto second_deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    do {
      outcome=partition_gate.poll();
      if (outcome.status!=CommitGatePollStatusV1::Pending) break;
      std::this_thread::yield();
    } while (std::chrono::steady_clock::now()<second_deadline);
    assert(outcome.status==CommitGatePollStatusV1::BusinessApplied &&
           outcome.cut && outcome.cut->ack().sequence==2 &&
           partition_state.reserved_lots({1,10,99})==5 &&
           executor.pending()==0 && !executor.faulted());
    partition_worker.stop();
    PreallocatedRiskOmsV1 replay_two(1,1,2,2,4);
    assert(replay_two.preload_limit({1,10,99},10));
    assert(replay_two.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(replay_two.seal());
    AsyncRiskOmsJournalWorkerV1 worker_two(
        partition_path,{7,11,*fingerprint},2,2,4);
    assert(worker_two.start()==Grc1WorkerStartStatusV1::Ready);
    assert(worker_two.bind_owner());
    CommitGateV1 gate_two(replay_two,make_grc1_worker_port(worker_two),7,11);
    assert(gate_two.initialize()==CommitGateInitStatusV1::Ready);
    assert(replay_two.reserved_lots({1,10,99})==5 &&
           gate_two.poll().status==CommitGatePollStatusV1::Idle &&
           gate_two.submit(context.second).status==
               CommitGateSubmitStatusV1::Replay);
    worker_two.stop();
  }
  std::filesystem::remove(partition_path);
  {
    PreallocatedRiskOmsV1 ring_state(1,1,2,2,4);
    assert(ring_state.preload_limit({1,10,99},10));
    assert(ring_state.preload_order(
        {1,901,1,10,7,99,8,contracts::Side::Buy}));
    assert(ring_state.seal());
    FakeJournal fake;
    fake.identity={7,11,*fingerprint};
    fake.file_identity={good_ack.device,good_ack.inode};
    fake.submit_status=Grc1SubmitStatusV1::Backpressure;
    CommitGateV1 ring_gate(ring_state,fake_port(fake),7,11);
    assert(ring_gate.initialize()==CommitGateInitStatusV1::Ready);
    runtime::InMemoryPartitionExecutorV1 executor(1,7,9,1,2);
    assert(executor.bind_producer() && executor.bind_owner());
    assert(executor.try_submit({1,1,7,9,1,0,0,1})==
           runtime::PartitionSubmitStatusV1::Accepted);
    struct RingContext {
      CommitGateV1* gate;
      RiskOmsCommandV1 command;
    } context{&ring_gate,command};
    runtime::PartitionTransitionV2 transition{
        &context,
        [](void* raw,const runtime::EventEnvelopeV1&) noexcept {
          auto& value=*static_cast<RingContext*>(raw);
          const auto status=value.gate->prepare_submission(value.command);
          if (status==CommitGatePrepareStatusV1::Ready)
            return runtime::PartitionPrepareStatusV2::Ready;
          if (status==CommitGatePrepareStatusV1::RetryLater)
            return runtime::PartitionPrepareStatusV2::RetryLater;
          return runtime::PartitionPrepareStatusV2::Fatal;
        },
        [](void* raw,const runtime::EventEnvelopeV1&) noexcept {
          static_cast<RingContext*>(raw)->gate->publish_prepared();
        }};
    assert(executor.drain_one_v2(transition)==
           runtime::PartitionDrainStatusV1::Backpressure);
    assert(executor.pending()==1 && !executor.faulted() &&
           fake.published_count==0 && ring_state.reserved_lots({1,10,99})==0);
    fake.submit_status=Grc1SubmitStatusV1::Accepted;
    assert(executor.drain_one_v2(transition)==
           runtime::PartitionDrainStatusV1::Drained);
    assert(executor.pending()==0 && fake.published_count==1 &&
           ring_gate.poll().status==CommitGatePollStatusV1::Pending &&
           ring_state.reserved_lots({1,10,99})==0);
  }
  std::filesystem::remove(directory);
}

#include <gtrader/execution/async_ingress_worker_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <new>
#include <source_location>
#include <thread>
#include <unistd.h>

namespace {
// Durable worker I/O can be delayed under parallel local test load. Keep a
// finite liveness bound without making scheduling latency a business failure.
constexpr auto kAsyncCompletionDeadline=std::chrono::seconds(30);
thread_local bool count_allocation{};
thread_local std::size_t allocation_count{};

gtrader::execution::TradeReportV1 trade(std::uint64_t event_id,
    std::uint64_t sequence,std::uint64_t execution_id) {
  return {{event_id,1,7,90,sequence,800,700,1},execution_id,
          101,3,10,4001,7,99,gtrader::contracts::Side::Buy,4,12345};
}

template<class T,class Poll>
std::optional<T> wait_for(Poll&& poll,
    std::source_location caller=std::source_location::current()) {
  const auto started=std::chrono::steady_clock::now();
  const auto deadline=started+kAsyncCompletionDeadline;
  std::optional<T> value;
  while (!(value=poll()) && std::chrono::steady_clock::now()<deadline)
    std::this_thread::yield();
  const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now()-started).count();
  if (!value || elapsed>=5000)
    std::fprintf(stderr,"ingress completion %s at %s:%u after %lld ms\n",
        value ? "slow" : "timed out",caller.file_name(),caller.line(),
        static_cast<long long>(elapsed));
  return value;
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
  using namespace gtrader;
  const execution::IngressStreamV1 stream{1,90,7,42};
  char directory[]="/tmp/gtrader-async-ingress-XXXXXX";
  assert(::mkdtemp(directory));
  const auto path=std::filesystem::path(directory)/"reports.gtw";
  {
    const auto reconciled_path=std::filesystem::path(directory)/"reconciled.gtw";
    const auto legacy=trade(61,1,561);
    const auto historical=trade(62,2,562);
    execution::IngressFileIdentityV1 reconciled_file{};
    const auto admit=[&](const execution::TradeReportV1& report) {
      return report.execution_id!=historical.execution_id;
    };
    {
      execution::ExecutionIngressJournal writer(reconciled_path,stream,{},
          execution::IngressOpenMode::CreateIfMissing,{},admit);
      assert(writer.healthy());
      reconciled_file=*writer.file_identity();
      assert(writer.commit_raw_trade(legacy).status==
          execution::IngressAppendStatus::RawDurable);
      assert(writer.classify_raw_trade().status==
          execution::IngressAppendStatus::BusinessApplied);
      assert(writer.commit_raw_trade(historical).status==
          execution::IngressAppendStatus::RawDurable);
    }
    std::atomic<bool> authority_valid{true};
    const auto verifier=[&](const execution::TradeReportV1& report,
        const execution::IngressReconciliationWitnessV1& witness) {
      return authority_valid.load() && report.execution_id==562 &&
             witness.authority_bytes==std::vector<std::uint8_t>{1,2,3};
    };
    {
      execution::ExecutionIngressJournal pending(reconciled_path,stream,{},
          execution::IngressOpenMode::RecoverExisting,{},admit,verifier);
      const auto cut=pending.validated_unclassified_raw_cut();
      assert(cut && pending.reconcile_unclassified_raw({1,*cut,{1,2,3}})
          .status==execution::IngressAppendStatus::ReconciliationCommitted);
    }
    execution::AsyncIngressWorkerHooksV1 hooks;
    hooks.strict_economic_admission=true;
    hooks.admit_economic=[&](const execution::TradeReportV1& report) {
      return admit(report) ? execution::EconomicAdmissionStatusV1::Authorized
                           : execution::EconomicAdmissionStatusV1::Rejected;
    };
    {
      execution::AsyncIngressWorkerV1 missing(
          reconciled_path,stream,reconciled_file,2,2,4,hooks);
      assert(missing.start()==execution::AsyncIngressStartStatusV1::SourceMismatch);
      assert(missing.recovered().empty() && !missing.recovered_cut());
    }
    hooks.verify_reconciliation=verifier;
    {
      authority_valid=false;
      execution::AsyncIngressWorkerV1 denied(
          reconciled_path,stream,reconciled_file,2,2,4,hooks);
      assert(denied.start()==execution::AsyncIngressStartStatusV1::SourceMismatch);
      assert(denied.recovered().empty() && !denied.recovered_cut());
    }
    authority_valid=true;
    {
      unsigned legacy_checks{};
      auto changing_hooks=hooks;
      changing_hooks.admit_economic=[&](const execution::TradeReportV1&) {
        return ++legacy_checks==1
            ? execution::EconomicAdmissionStatusV1::Authorized
            : execution::EconomicAdmissionStatusV1::Rejected;
      };
      execution::AsyncIngressWorkerV1 stale(
          reconciled_path,stream,reconciled_file,2,2,4,changing_hooks);
      assert(stale.start()==
             execution::AsyncIngressStartStatusV1::UnsupportedSource);
      assert(stale.recovered().empty() && !stale.recovered_cut());
    }
    execution::AsyncIngressWorkerV1 worker(
        reconciled_path,stream,reconciled_file,2,2,4,hooks);
    assert(worker.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(worker.recovered().size()==2 &&
           worker.recovered()[1].report.execution_id==562 &&
           worker.recovered_cut() &&
           worker.recovered_cut()->prefix.sequence==2);
    assert(worker.bind_owner());
    assert(worker.try_submit_trade(trade(63,3,563))==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto next=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return worker.try_poll(); });
    assert(next && next->status==
           execution::AsyncIngressCompletionStatusV1::BusinessApplied &&
           next->cut && next->cut->prefix.sequence==3);
    const auto before=std::filesystem::file_size(reconciled_path);
    authority_valid=false;
    assert(worker.try_submit_trade(historical)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto denied=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return worker.try_poll(); });
    assert(denied && denied->status==
           execution::AsyncIngressCompletionStatusV1::Unavailable &&
           denied->result.ack!=execution::AckLevel::BusinessApplied &&
           !denied->cut && worker.faulted());
    assert(worker.recovered().empty() && !worker.recovered_cut());
    worker.stop();
    assert(std::filesystem::file_size(reconciled_path)==before);
    authority_valid=true;
    execution::AsyncIngressWorkerV1 restarted(
        reconciled_path,stream,reconciled_file,2,2,4,hooks);
    assert(restarted.start()==execution::AsyncIngressStartStatusV1::Ready &&
           restarted.bind_owner());
    authority_valid=false;
    assert(restarted.try_submit_non_economic({64,1,7,90,4,800,700,1})==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto blocked=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return restarted.try_poll(); });
    assert(blocked && blocked->status==
           execution::AsyncIngressCompletionStatusV1::Unavailable &&
           blocked->result.ack==execution::AckLevel::TransportAccepted &&
           !blocked->cut && restarted.faulted());
    restarted.stop();
    assert(std::filesystem::file_size(reconciled_path)==before);
    authority_valid=true;
    hooks.before_sync=[&](int) {
      authority_valid=false;
      return 0;
    };
    execution::AsyncIngressWorkerV1 interrupted(
        reconciled_path,stream,reconciled_file,2,2,4,hooks);
    assert(interrupted.start()==execution::AsyncIngressStartStatusV1::Ready &&
           interrupted.bind_owner());
    assert(interrupted.try_submit_trade(trade(65,4,565))==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto raw=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return interrupted.try_poll(); });
    assert(raw && raw->status==
           execution::AsyncIngressCompletionStatusV1::RawDurableUnclassified &&
           raw->result.ack==execution::AckLevel::DurableCommitted &&
           !raw->cut && interrupted.faulted());
    interrupted.stop();
    authority_valid=true;
    execution::ExecutionIngressJournal pending(reconciled_path,stream,{},
        execution::IngressOpenMode::RecoverExisting,{},admit,verifier);
    assert(pending.recovery_status()==
           execution::JournalRecoveryStatus::UnclassifiedRaw &&
           pending.unclassified_raw_report()->execution_id==565);
  }
  execution::IngressFileIdentityV1 identity{};
  {
    execution::ExecutionIngressJournal create(path,stream);
    assert(create.healthy());
    identity=*create.file_identity();
  }
  {
    execution::AsyncIngressWorkerV1 worker(
        path,stream,identity,2,2,4);
    assert(worker.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(worker.bind_owner());
    const auto first=trade(41,1,501);
    std::atomic<std::uint64_t> storage_calls{};
    runtime::GuardedStoragePortV1 storage(&storage_calls,
        [](void* context) noexcept {
          static_cast<std::atomic<std::uint64_t>*>(context)->fetch_add(1);
          return true;
        });
    execution::AsyncIngressSubmitStatusV1 submitted{};
    count_allocation=true;
    {
      runtime::HotPathIoScopeV1 scope;
      assert(!storage.try_perform());
      submitted=worker.try_submit_trade(first);
    }
    count_allocation=false;
    assert(submitted==execution::AsyncIngressSubmitStatusV1::TransportAccepted &&
           allocation_count==0 && storage_calls.load()==0);
    const auto completion=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return worker.try_poll(); });
    assert(completion && completion->status==
           execution::AsyncIngressCompletionStatusV1::BusinessApplied &&
           completion->result.ack==execution::AckLevel::BusinessApplied &&
           completion->report.execution_id==501 &&
           completion->cut && completion->cut->file.device==identity.device &&
           completion->cut->file.inode==identity.inode &&
           completion->cut->prefix.sequence==1 &&
           completion->cut->prefix.byte_size>0);
    assert(worker.try_submit_trade(first)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto replay=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return worker.try_poll(); });
    assert(replay && replay->status==
           execution::AsyncIngressCompletionStatusV1::Replay &&
           !replay->cut);
    auto changed=first;
    changed.execution_id=502;
    assert(worker.try_submit_trade(changed)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto conflict=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return worker.try_poll(); });
    assert(conflict && conflict->status==
           execution::AsyncIngressCompletionStatusV1::Rejected &&
           !conflict->cut);
    const auto gap=trade(43,3,503);
    assert(worker.try_submit_trade(gap)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto missing=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return worker.try_poll(); });
    assert(missing && missing->result.status==
           execution::IngressAppendStatus::SequenceGap &&
           !missing->cut);
    const runtime::EventEnvelopeV1 informational{42,1,7,90,2,800,700,1};
    assert(worker.try_submit_non_economic(informational)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto classified=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return worker.try_poll(); });
    assert(classified && classified->status==
           execution::AsyncIngressCompletionStatusV1::ClassifiedNoEconomic &&
           classified->cut && classified->cut->prefix.sequence==2);
    worker.stop();
    assert(worker.unresolved_event_ids().empty());
  }
  {
    execution::AsyncIngressWorkerV1 recovered(
        path,stream,identity,2,2,4);
    assert(recovered.start()==execution::AsyncIngressStartStatusV1::Ready);
    const auto events=recovered.recovered();
    assert(events.size()==2 && events[0].economic &&
           events[0].report.execution_id==501 &&
           !events[1].economic &&
           events[1].report.envelope.producer_sequence==2);
    const auto cut=recovered.recovered_cut();
    assert(cut && cut->prefix.sequence==2 &&
           cut->file.inode==identity.inode);
    assert(recovered.bind_owner() && !recovered.try_poll());
    std::atomic<execution::AsyncIngressSubmitStatusV1> outsider_status{};
    std::thread outsider([&] {
      outsider_status.store(recovered.try_submit_trade(trade(43,3,503)));
      assert(!recovered.try_poll());
    });
    outsider.join();
    assert(outsider_status.load()==
           execution::AsyncIngressSubmitStatusV1::WrongThread);
    assert(recovered.try_submit_trade(trade(43,3,503))==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto next=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return recovered.try_poll(); });
    assert(next && next->status==
           execution::AsyncIngressCompletionStatusV1::BusinessApplied &&
           next->cut && next->cut->prefix.sequence==3);
    recovered.stop();
  }
  {
    auto wrong=identity;
    ++wrong.inode;
    execution::AsyncIngressWorkerV1 mismatch(path,stream,wrong,2,2,4);
    assert(mismatch.start()==
           execution::AsyncIngressStartStatusV1::SourceMismatch);
    execution::AsyncIngressWorkerV1 too_small(path,stream,identity,2,2,1);
    assert(too_small.start()==
           execution::AsyncIngressStartStatusV1::CapacityExceeded);
  }
  {
    const auto strict_path=std::filesystem::path(directory)/"strict.gtw";
    execution::IngressFileIdentityV1 strict_identity{};
    {
      execution::ExecutionIngressJournal create(strict_path,stream);
      assert(create.healthy());
      strict_identity=*create.file_identity();
    }
    execution::AsyncIngressWorkerHooksV1 missing;
    missing.strict_economic_admission=true;
    execution::AsyncIngressWorkerV1 no_validator(
        strict_path,stream,strict_identity,2,2,4,missing);
    assert(no_validator.start()==
           execution::AsyncIngressStartStatusV1::InvalidConfig);
    std::atomic<execution::EconomicAdmissionStatusV1> admission{
        execution::EconomicAdmissionStatusV1::Authorized};
    std::atomic<bool> checked_on_worker{false};
    std::atomic<bool> pause_before_pop{false};
    const auto owner=std::this_thread::get_id();
    execution::AsyncIngressWorkerHooksV1 hooks;
    hooks.strict_economic_admission=true;
    hooks.pause_before_pop=&pause_before_pop;
    hooks.admit_economic=[&](const execution::TradeReportV1&) {
      checked_on_worker.store(std::this_thread::get_id()!=owner,
                              std::memory_order_release);
      return admission.load(std::memory_order_acquire);
    };
    const auto first=trade(71,1,571);
    {
      execution::AsyncIngressWorkerV1 provision(
          strict_path,stream,strict_identity,2,2,4,hooks);
      assert(provision.start()==execution::AsyncIngressStartStatusV1::Ready);
      assert(provision.recovered().empty() && !provision.recovered_cut());
      provision.stop();
    }
    {
      execution::ExecutionIngressJournal legacy(
          strict_path,stream,{},execution::IngressOpenMode::RecoverExisting,
          strict_identity);
      const auto cut=legacy.validated_wal_cut();
      assert(cut);
      assert(legacy.append(first).status==
             execution::IngressAppendStatus::AdmissionUnavailable);
      assert(legacy.validated_wal_cut()==cut);
    }
    execution::AsyncIngressWorkerV1 strict(
        strict_path,stream,strict_identity,2,2,4,hooks);
    assert(strict.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(strict.bind_owner());
    assert(strict.try_submit_trade(first)==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto allowed=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return strict.try_poll(); });
    assert(allowed && allowed->status==
           execution::AsyncIngressCompletionStatusV1::BusinessApplied &&
           allowed->cut && allowed->cut->prefix.sequence==1 &&
           checked_on_worker.load());
    admission.store(execution::EconomicAdmissionStatusV1::Rejected);
    pause_before_pop.store(true,std::memory_order_release);
    assert(strict.try_submit_trade(trade(72,2,572))==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    assert(strict.try_submit_trade(trade(73,3,573))==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    pause_before_pop.store(false,std::memory_order_release);
    const auto denied=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return strict.try_poll(); });
    assert(denied && denied->status==
           execution::AsyncIngressCompletionStatusV1::RawDurableUnclassified &&
           !denied->cut && strict.faulted());
    strict.stop();
    const auto unresolved=strict.unresolved_event_ids();
    assert(unresolved.size()==1 && unresolved[0]==73);
    admission.store(execution::EconomicAdmissionStatusV1::Authorized);
    execution::AsyncIngressWorkerV1 tainted(
        strict_path,stream,strict_identity,2,2,4,hooks);
    assert(tainted.start()==
           execution::AsyncIngressStartStatusV1::UnclassifiedRaw);
    assert(tainted.recovered_unclassified_raw() &&
           tainted.recovered_unclassified_raw()->execution_id==572);
    execution::AsyncIngressWorkerV1 recovered_strict(
        strict_path,stream,strict_identity,2,2,4,hooks);
    assert(recovered_strict.start()==
           execution::AsyncIngressStartStatusV1::UnclassifiedRaw);
    recovered_strict.stop();
    execution::ExecutionIngressJournal inspect(
        strict_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        strict_identity,[](const execution::TradeReportV1&) {
          return true;
        });
    assert(!inspect.healthy() && inspect.ledger().snapshot().empty() &&
           inspect.last_classified_sequence()==0 &&
           !inspect.validated_complete_prefix_cut());
  }
  {
    const auto changed_path=std::filesystem::path(directory)/"changed.gtw";
    execution::IngressFileIdentityV1 changed_identity{};
    {
      execution::ExecutionIngressJournal create(changed_path,stream);
      assert(create.healthy());
      changed_identity=*create.file_identity();
    }
    std::atomic<bool> pause{true},entered{};
    std::atomic<execution::EconomicAdmissionStatusV1> admission{
        execution::EconomicAdmissionStatusV1::Authorized};
    execution::AsyncIngressWorkerHooksV1 hooks;
    hooks.strict_economic_admission=true;
    hooks.admit_economic=[&](const execution::TradeReportV1&) {
      return admission.load(std::memory_order_acquire);
    };
    hooks.pause_after_durable=&pause;
    hooks.entered_after_durable=&entered;
    execution::AsyncIngressWorkerV1 changed(
        changed_path,stream,changed_identity,2,2,4,hooks);
    assert(changed.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(changed.bind_owner());
    assert(changed.try_submit_trade(trade(81,1,581))==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto deadline=std::chrono::steady_clock::now()+
        kAsyncCompletionDeadline;
    while (!entered.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(entered.load());
    admission.store(execution::EconomicAdmissionStatusV1::Unavailable,
                    std::memory_order_release);
    pause.store(false,std::memory_order_release);
    const auto withheld=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return changed.try_poll(); });
    assert(withheld && withheld->status==
           execution::AsyncIngressCompletionStatusV1::RawDurableUnclassified &&
           !withheld->cut && changed.faulted());
    changed.stop();
    execution::ExecutionIngressJournal inspect(
        changed_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        changed_identity,[](const execution::TradeReportV1&) {
          return false;
        });
    assert(!inspect.healthy() && inspect.recovery_status()==
           execution::JournalRecoveryStatus::UnclassifiedRaw &&
           inspect.ledger().snapshot().empty());
    execution::AsyncIngressWorkerV1 restart(
        changed_path,stream,changed_identity,2,2,4,hooks);
    assert(restart.start()==
           execution::AsyncIngressStartStatusV1::UnclassifiedRaw);
  }
  {
    const auto migration_path=std::filesystem::path(directory)/"migration.gtw";
    execution::IngressFileIdentityV1 file{};
    execution::IngressClassifiedPrefixCutV1 prior{};
    const auto historical=trade(101,1,601);
    {
      execution::ExecutionIngressJournal writer(migration_path,stream);
      assert(writer.append(historical).ack==execution::AckLevel::BusinessApplied);
      assert(writer.append_non_economic({102,1,7,90,2,800,700,1}).ack==
             execution::AckLevel::BusinessApplied);
      file=*writer.file_identity();
      prior=*writer.validated_complete_prefix_cut();
    }
    execution::AsyncIngressWorkerHooksV1 hooks;
    hooks.strict_economic_admission=true;
    hooks.admit_economic=[](const execution::TradeReportV1&) {
      return execution::EconomicAdmissionStatusV1::Rejected;
    };
    {
      execution::AsyncIngressWorkerV1 rejected(
          migration_path,stream,file,2,2,4,hooks);
      assert(rejected.start()==execution::AsyncIngressStartStatusV1::SourceMismatch);
      assert(std::filesystem::file_size(migration_path)==prior.byte_size);
    }
    const auto admit=[](const execution::TradeReportV1&) { return true; };
    hooks.admit_economic=[](const execution::TradeReportV1&) {
      return execution::EconomicAdmissionStatusV1::Authorized;
    };
    {
      auto revoked=hooks;
      bool authorized=true;
      revoked.admit_economic=[&](const execution::TradeReportV1&) {
        return authorized ? execution::EconomicAdmissionStatusV1::Authorized
                          : execution::EconomicAdmissionStatusV1::Rejected;
      };
      revoked.before_sync=[&](int) {
        authorized=false;
        return 0;
      };
      execution::AsyncIngressWorkerV1 raced(
          migration_path,stream,file,2,2,4,revoked);
      assert(raced.start()==execution::AsyncIngressStartStatusV1::Unavailable);
      assert(raced.recovered().empty() && !raced.recovered_cut());
    }
    const auto policy_size=std::filesystem::file_size(migration_path);
    assert(policy_size>prior.byte_size);
    {
      bool authorized=true;
      execution::ExecutionIngressJournal reopened(migration_path,stream,
          [&](int) { authorized=false; return 0; },
          execution::IngressOpenMode::RecoverExisting,file,
          [&](const execution::TradeReportV1&) { return authorized; });
      assert(reopened.recovery_status()==
                 execution::JournalRecoveryStatus::SourceMismatch &&
             reopened.ledger().snapshot().empty() &&
             !reopened.validated_complete_prefix_cut());
    }
    for (int attempt=0;attempt<2;++attempt) {
      execution::AsyncIngressWorkerV1 migrated(
          migration_path,stream,file,2,2,4,hooks);
      assert(migrated.start()==execution::AsyncIngressStartStatusV1::Ready);
      const auto cut=migrated.recovered_cut();
      assert(cut && cut->prefix.sequence==prior.sequence &&
             cut->prefix.byte_size>prior.byte_size);
      migrated.stop();
      assert(std::filesystem::file_size(migration_path)==policy_size);
      assert(!execution::ExecutionIngressJournal::observed_raw_corrections(
          migration_path,stream,file));
      assert(execution::ExecutionIngressJournal::observed_raw_corrections(
          migration_path,stream,file,{},admit,&historical));
    }
    {
      execution::ExecutionIngressJournal reopened(
          migration_path,stream,{},execution::IngressOpenMode::RecoverExisting,
          file,admit);
      const auto current=reopened.validated_complete_prefix_cut();
      assert(current && current->byte_size==policy_size &&
             reopened.validates_complete_prefix_cut(prior) &&
             reopened.validates_complete_prefix_cut(*current));
      assert(reopened.append_non_economic({103,1,7,90,3,800,700,1}).ack==
             execution::AckLevel::BusinessApplied);
      assert(reopened.validates_complete_prefix_cut(prior) &&
             reopened.validates_complete_prefix_cut(*current));
    }
    execution::ExecutionIngressJournal omitted(
        migration_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        file);
    assert(!omitted.healthy() && omitted.ledger().snapshot().empty());
  }
  const auto paused_path=std::filesystem::path(directory)/"paused.gtw";
  execution::IngressFileIdentityV1 paused_identity{};
  {
    execution::ExecutionIngressJournal create(paused_path,stream);
    assert(create.healthy());
    paused_identity=*create.file_identity();
  }
  {
    std::atomic<bool> pause{true};
    execution::AsyncIngressWorkerHooksV1 hooks;
    hooks.pause_before_pop=&pause;
    execution::AsyncIngressWorkerV1 paused(
        paused_path,stream,paused_identity,2,1,4,hooks);
    assert(paused.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(paused.bind_owner());
    count_allocation=true;
    const auto first=paused.try_submit_trade(trade(51,1,551));
    const auto second=paused.try_submit_trade(trade(52,2,552));
    const auto full=paused.try_submit_trade(trade(53,3,553));
    count_allocation=false;
    assert(first==execution::AsyncIngressSubmitStatusV1::TransportAccepted &&
           second==execution::AsyncIngressSubmitStatusV1::TransportAccepted &&
           full==execution::AsyncIngressSubmitStatusV1::Backpressure &&
           allocation_count==0);
    paused.stop();
    const auto unresolved=paused.unresolved_event_ids();
    assert(unresolved.size()==2 && unresolved[0]==51 && unresolved[1]==52);
    execution::ExecutionIngressJournal empty(
        paused_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        paused_identity);
    assert(empty.healthy() && empty.last_durable_sequence()==0);
  }
  const auto full_path=std::filesystem::path(directory)/"full.gtw";
  execution::IngressFileIdentityV1 full_identity{};
  {
    execution::ExecutionIngressJournal create(full_path,stream);
    assert(create.healthy());
    full_identity=*create.file_identity();
  }
  {
    execution::AsyncIngressWorkerV1 full(
        full_path,stream,full_identity,2,1,4);
    assert(full.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(full.bind_owner());
    assert(full.try_submit_trade(trade(61,1,561))==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto deadline=std::chrono::steady_clock::now()+
        kAsyncCompletionDeadline;
    while (full.pending_completions()!=1 &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(full.pending_completions()==1);
    assert(full.try_submit_trade(trade(62,2,562))==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    assert(full.try_submit_trade(trade(63,3,563))==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    assert(full.try_submit_trade(trade(64,4,564))==
           execution::AsyncIngressSubmitStatusV1::Backpressure);
    for (std::uint64_t sequence=1;sequence<=3;++sequence) {
      const auto completion=wait_for<execution::AsyncIngressCompletionV1>(
          [&] { return full.try_poll(); });
      if (!completion || completion->status!=
              execution::AsyncIngressCompletionStatusV1::BusinessApplied ||
          !completion->cut || completion->cut->prefix.sequence!=sequence)
        std::fprintf(stderr,
            "ingress full-ring expected=%llu observed_event=%llu status=%d "
            "cut_sequence=%llu pending=%zu faulted=%d\n",
            static_cast<unsigned long long>(sequence),
            static_cast<unsigned long long>(completion ?
                completion->report.envelope.event_id : 0),
            completion ? static_cast<int>(completion->status) : -1,
            static_cast<unsigned long long>(completion && completion->cut ?
                completion->cut->prefix.sequence : 0),
            full.pending_completions(),static_cast<int>(full.faulted()));
      assert(completion && completion->status==
             execution::AsyncIngressCompletionStatusV1::BusinessApplied &&
             completion->cut && completion->cut->prefix.sequence==sequence);
    }
    full.stop();
    assert(full.unresolved_event_ids().empty());
  }
  const auto durable_path=std::filesystem::path(directory)/"durable.gtw";
  execution::IngressFileIdentityV1 durable_identity{};
  {
    execution::ExecutionIngressJournal create(durable_path,stream);
    assert(create.healthy());
    durable_identity=*create.file_identity();
  }
  {
    std::atomic<bool> pause{true},entered{};
    execution::AsyncIngressWorkerHooksV1 hooks;
    hooks.pause_after_durable=&pause;
    hooks.entered_after_durable=&entered;
    execution::AsyncIngressWorkerV1 durable(
        durable_path,stream,durable_identity,2,2,4,hooks);
    assert(durable.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(durable.bind_owner());
    assert(durable.try_submit_trade(trade(71,1,571))==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto deadline=std::chrono::steady_clock::now()+
        kAsyncCompletionDeadline;
    while (!entered.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(entered.load(std::memory_order_acquire) && !durable.try_poll());
    durable.stop();
    const auto unresolved=durable.unresolved_event_ids();
    assert(unresolved.size()==1 && unresolved[0]==71);
  }
  {
    execution::AsyncIngressWorkerV1 recovered(
        durable_path,stream,durable_identity,2,2,4);
    assert(recovered.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(recovered.recovered().size()==1 &&
           recovered.recovered()[0].report.execution_id==571);
    assert(recovered.recovered_cut() &&
           recovered.recovered_cut()->prefix.sequence==1);
    recovered.stop();
  }
  const auto stale_path=std::filesystem::path(directory)/"stale.gtw";
  execution::IngressFileIdentityV1 stale_identity{};
  {
    execution::ExecutionIngressJournal create(stale_path,stream);
    assert(create.healthy());
    stale_identity=*create.file_identity();
  }
  {
    execution::AsyncIngressWorkerV1 stale(
        stale_path,stream,stale_identity,2,2,4);
    assert(stale.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(stale.bind_owner());
    assert(stale.try_submit_non_economic({82,1,7,90,2,800,700,1})==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto informational=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return stale.try_poll(); });
    assert(informational && informational->status==
           execution::AsyncIngressCompletionStatusV1::ClassifiedNoEconomic);
    for (int attempt=0;attempt<2;++attempt) {
      assert(stale.try_submit_trade(trade(81,1,581))==
             execution::AsyncIngressSubmitStatusV1::TransportAccepted);
      const auto rejected=wait_for<execution::AsyncIngressCompletionV1>(
          [&] { return stale.try_poll(); });
      assert(rejected && rejected->status==
             execution::AsyncIngressCompletionStatusV1::Rejected &&
             rejected->result.status==execution::IngressAppendStatus::OutOfOrder &&
             !rejected->cut);
    }
    stale.stop();
  }
  const auto unpolled_path=std::filesystem::path(directory)/"unpolled.gtw";
  execution::IngressFileIdentityV1 unpolled_identity{};
  {
    execution::ExecutionIngressJournal create(unpolled_path,stream);
    assert(create.healthy());
    unpolled_identity=*create.file_identity();
  }
  {
    execution::AsyncIngressWorkerV1 unpolled(
        unpolled_path,stream,unpolled_identity,2,2,4);
    assert(unpolled.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(unpolled.bind_owner());
    assert(unpolled.try_submit_trade(trade(91,1,591))==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto deadline=std::chrono::steady_clock::now()+
        kAsyncCompletionDeadline;
    while (unpolled.pending_completions()!=1 &&
           std::chrono::steady_clock::now()<deadline)
      std::this_thread::yield();
    assert(unpolled.pending_completions()==1);
    unpolled.stop();
    const auto unresolved=unpolled.unresolved_event_ids();
    assert(unresolved.size()==1 && unresolved[0]==91);
  }
  const auto conflict_path=std::filesystem::path(directory)/"conflict.gtw";
  execution::IngressFileIdentityV1 conflict_identity{};
  {
    execution::ExecutionIngressJournal create(conflict_path,stream);
    assert(create.healthy());
    conflict_identity=*create.file_identity();
  }
  {
    execution::AsyncIngressWorkerV1 conflict_worker(
        conflict_path,stream,conflict_identity,2,2,4);
    assert(conflict_worker.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(conflict_worker.bind_owner());
    assert(conflict_worker.try_submit_trade(trade(101,1,601))==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto first=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return conflict_worker.try_poll(); });
    assert(first && first->status==
           execution::AsyncIngressCompletionStatusV1::BusinessApplied);
    assert(conflict_worker.try_submit_trade(trade(102,2,601))==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto second=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return conflict_worker.try_poll(); });
    assert(second && second->status==
           execution::AsyncIngressCompletionStatusV1::DurableUnapplied &&
           second->result.ack==execution::AckLevel::DurableCommitted &&
           !second->cut && conflict_worker.faulted());
    conflict_worker.stop();
    assert(conflict_worker.unresolved_event_ids().empty());
  }
  {
    execution::AsyncIngressWorkerV1 quarantined(
        conflict_path,stream,conflict_identity,2,2,4);
    assert(quarantined.start()!=execution::AsyncIngressStartStatusV1::Ready);
  }
  const auto cancel_path=std::filesystem::path(directory)/"cancel.gtw";
  execution::IngressFileIdentityV1 cancel_identity{};
  {
    execution::ExecutionIngressJournal create(cancel_path,stream);
    assert(create.healthy());
    const contracts::ExternalCancelConfirmedV1 confirmed{
        {81,1,7,90,1,301,1001,1},7,5001,8001,41,
        10,1001,1,1101,99,contracts::Side::Buy,2};
    assert(create.append_cancel_confirmed(confirmed).ack==
           execution::AckLevel::BusinessApplied);
    cancel_identity=*create.file_identity();
  }
  {
    execution::AsyncIngressWorkerV1 unsupported(
        cancel_path,stream,cancel_identity,2,2,4);
    assert(unsupported.start()==
           execution::AsyncIngressStartStatusV1::UnsupportedSource);
  }
  {
    const auto caller=std::this_thread::get_id();
    std::thread::id factory_thread{},verifier_thread{};
    execution::AsyncIngressWorkerHooksV1 hooks;
    hooks.make_cancel_verifier=[&](execution::ExecutionIngressJournal& source) {
      factory_thread=std::this_thread::get_id();
      return [&source,&verifier_thread,caller,stream](
          const contracts::ExternalCancelConfirmedV1& fact,
          const execution::AsyncIngressSourceCutV1& cut) {
        verifier_thread=std::this_thread::get_id();
        return verifier_thread!=caller && source.healthy() &&
            source.cancel_facts_snapshot()==
                std::vector<contracts::ExternalCancelConfirmedV1>{fact} &&
            cut.stream.epoch==stream.epoch && cut.file.inode &&
            cut.prefix.sequence==fact.envelope.producer_sequence;
      };
    };
    execution::AsyncIngressWorkerV1 recovered(
        cancel_path,stream,cancel_identity,2,2,4,std::move(hooks));
    assert(recovered.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(factory_thread!=caller && verifier_thread==factory_thread);
    assert(recovered.recovered().size()==1 &&
           recovered.recovered()[0].cancel &&
           recovered.recovered()[0].cancel->cancel_ack_id==8001);
    assert(recovered.recovered_cut() &&
           recovered.recovered_cut()->prefix.sequence==1);
    recovered.stop();
  }
  const auto failed_path=std::filesystem::path(directory)/"failed.gtw";
  execution::IngressFileIdentityV1 failed_identity{};
  {
    execution::ExecutionIngressJournal create(failed_path,stream);
    assert(create.healthy());
    failed_identity=*create.file_identity();
  }
  {
    execution::AsyncIngressWorkerHooksV1 hooks;
    hooks.before_sync=[](int) { errno=EIO; return -1; };
    execution::AsyncIngressWorkerV1 failed(
        failed_path,stream,failed_identity,2,2,4,hooks);
    assert(failed.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(failed.bind_owner());
    assert(failed.try_submit_trade(trade(91,1,591))==
           execution::AsyncIngressSubmitStatusV1::TransportAccepted);
    const auto completion=wait_for<execution::AsyncIngressCompletionV1>(
        [&] { return failed.try_poll(); });
    assert(completion && completion->status!=
           execution::AsyncIngressCompletionStatusV1::BusinessApplied &&
           !completion->cut && failed.faulted());
    failed.stop();
  }
  std::filesystem::remove_all(directory);
}

#include <gtrader/strategy_sim/strategy_quote_event_loop_v1.hpp>
#include <gtrader/runtime/in_memory_partition_scheduler_v1.hpp>
#include <gtrader/runtime/trading_application_host_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <new>
#include <string>
#include <string_view>
#include <unistd.h>

#include "observed_pread.hpp"

namespace {
using namespace gtrader;
using namespace gtrader::strategy_sim;

using Submit=runtime::PartitionSubmitStatusV1;
using Drain=runtime::PartitionDrainStatusV1;
using Durability=StrategyQuoteDurabilityV1;
using Start=StrategyQuoteStartStatusV1;
using Mode=DecisionJournalOpenModeV1;
using Clock=std::chrono::steady_clock;
thread_local bool measure_allocations{};
thread_local std::size_t allocations{};
std::size_t tick_samples{};
Clock::duration total_tick{},max_tick{};
std::size_t worker_samples{};
std::chrono::nanoseconds total_worker{},max_worker{};

template<class Predicate>
void until(Predicate predicate) {
  const auto deadline=Clock::now()+std::chrono::seconds(5);
  while (!predicate()) {
    assert(Clock::now()<deadline);
    std::this_thread::yield();
  }
}

runtime::EventLoopTickResultV1 tick(StrategyQuoteEventLoopV1& loop) {
  measure_allocations=true;
  const auto start=Clock::now();
  const auto result=loop.tick();
  const auto elapsed=Clock::now()-start;
  measure_allocations=false;
  ++tick_samples;
  total_tick+=elapsed;
  max_tick=std::max(max_tick,elapsed);
  return result;
}

StrategyQuoteCompletionV1 take(StrategyQuoteEventLoopV1& loop) {
  std::optional<StrategyQuoteCompletionV1> result;
  until([&] {
    (void)tick(loop);
    measure_allocations=true;
    result=loop.try_take();
    measure_allocations=false;
    return result.has_value();
  });
  ++worker_samples;
  total_worker+=result->worker_elapsed;
  max_worker=std::max(max_worker,result->worker_elapsed);
  return *result;
}

std::string bytes(const std::filesystem::path& path) {
  std::ifstream input(path,std::ios::binary);
  assert(input);
  return {std::istreambuf_iterator<char>(input),{}};
}

template<class Take>
void traced_candidate(bool scheduled,Take take_candidate) {
  const std::string_view begin=scheduled ?
      "GTRADER_SPSC_BEGIN:scheduled_strategy_owner\n" :
      "GTRADER_SPSC_BEGIN:strategy_owner\n";
  const std::string_view end=scheduled ?
      "GTRADER_SPSC_END:scheduled_strategy_owner\n" :
      "GTRADER_SPSC_END:strategy_owner\n";
  assert(::write(STDERR_FILENO,begin.data(),begin.size())==
         static_cast<ssize_t>(begin.size()));
  if (std::getenv("GTRADER_SPSC_TRACE_INJECT_IO")) {
    const int descriptor=::open("/dev/null",O_RDONLY);
    assert(descriptor>=0);
    assert(::close(descriptor)==0);
  }
  const auto candidate=take_candidate();
  assert(::write(STDERR_FILENO,end.data(),end.size())==
         static_cast<ssize_t>(end.size()));
  assert(candidate.durability==Durability::Recorded && candidate.decision.intent &&
         candidate.fresh_candidate);
}
}

void* operator new(std::size_t size) {
  if (measure_allocations) ++allocations;
  if (void* value=std::malloc(size ? size : 1)) return value;
  throw std::bad_alloc();
}
void operator delete(void* value) noexcept { std::free(value); }
void operator delete(void* value,std::size_t) noexcept { std::free(value); }

int main() {
  namespace fs=std::filesystem;
  const auto dir=fs::temp_directory_path()/
      ("gtrader-strategy-loop-"+std::to_string(::getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  const auto reference_path=dir/"reference.grf";
  const auto decision_path=dir/"decision.gqd";
  const QuoteSourceV1 source{1,20,3,7};
  const StrategyIntentConfigV1 config{
      source,10,300,7,99,contracts::Side::Buy,105,4,1000,10,10};
  const contracts::MarketReferenceV1 reference{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  market_reference::DurableMarketReferenceV1 catalog(reference_path);
  assert(catalog.publish(1,reference)==
         market_reference::ReferencePublishStatusV1::Published);
  const auto cut=catalog.current();
  assert(cut);
  const NormalizedTopOfBookV1 first{
      source,1,7,99,100,101,{2,1,20241128},100,104,2,3};
  auto second=first;
  second.sequence=2;
  second.exchange_time_ns=102;
  second.receive_time_ns=103;
  second.ask_ticks=106;
  auto third=second;
  third.sequence=3;
  third.exchange_time_ns=103;
  third.receive_time_ns=104;
  auto fourth=third;
  fourth.sequence=4;
  constexpr std::size_t proof_budget=4096;
  constexpr std::size_t first_prefix_bytes=2*276;
  const auto trace=std::getenv("GTRADER_SPSC_TRACE_WINDOW");
  const bool scheduled_trace=trace && std::string_view(trace)=="scheduled_strategy_owner";
  const auto run_hosted_strategy=[&](Mode mode) {
    using HostStatus=runtime::TradingApplicationStatusV1;
    using HostState=runtime::TradingApplicationStateV1;
    using HostExit=runtime::TradingApplicationExitV1;
    struct Lifecycle {
      bool producer_quiesced{};
      std::optional<HostExit> exit;
      std::optional<StrategyQuoteUnresolvedV1> unresolved;
    } lifecycle;
    const auto hosted_path=dir/"hosted-decision.gqd";
    std::atomic<bool> hold_sync{},sync_waiting{};
    const bool slow_worker=mode==Mode::CreateNew && !scheduled_trace;
    std::function<int(int)> sync;
    if (slow_worker) sync=[&](int fd) {
      if (hold_sync.load(std::memory_order_acquire)) {
        sync_waiting.store(true,std::memory_order_release);
        hold_sync.wait(true,std::memory_order_acquire);
      }
      return ::fsync(fd);
    };
    StrategyQuoteEventLoopV1 loop(hosted_path,config,reference_path,
        mode,cut,2,std::move(sync));
    assert(loop.enable_fresh_candidates(proof_budget));
    runtime::TradingApplicationHostV1 host(1);
    assert(loop.register_with(host,{&lifecycle,
        [](void* context) noexcept {
          return static_cast<Lifecycle*>(context)->producer_quiesced;
        },
        [](void* context,HostExit exit,
           std::optional<StrategyQuoteUnresolvedV1> unresolved) noexcept {
          auto& observation=*static_cast<Lifecycle*>(context);
          observation.exit=exit;
          observation.unresolved=unresolved;
        }})==HostStatus::Ok);
    assert(host.start()==HostStatus::Ok && loop.bind_producer());
    if (mode==Mode::RecoverExisting)
      assert(loop.recovered_prefix().size()==1 && loop.recovered_prefix().front().quote==first);
    hold_sync.store(slow_worker,std::memory_order_release);
    assert(loop.try_submit(first,105)==Submit::Accepted);
    assert(host.request_stop()==HostStatus::Ok && host.finish()==HostStatus::Pending);
    assert(loop.try_submit(second,106)==Submit::Closed);
    if (slow_worker) {
      until([&] {
        runtime::PartitionVisitV1 visit;
        assert(host.run(std::span(&visit,1)).status==HostStatus::Ok);
        return sync_waiting.load(std::memory_order_acquire);
      });
      assert(host.finish()==HostStatus::Pending && !loop.try_take());
      hold_sync.store(false,std::memory_order_release);
      hold_sync.notify_one();
    }
    const auto take_hosted=[&] {
      std::optional<StrategyQuoteCompletionV1> result;
      until([&] {
        runtime::PartitionVisitV1 visit;
        measure_allocations=true;
        const auto run=host.run(std::span(&visit,1));
        result=loop.try_take();
        measure_allocations=false;
        assert(run.status==HostStatus::Ok && run.visited==1);
        return result.has_value();
      });
      return *result;
    };
    if (scheduled_trace) traced_candidate(true,take_hosted);
    else {
      const auto result=take_hosted();
      assert(result.durability==(mode==Mode::CreateNew
          ? Durability::Recorded : Durability::Replay));
    }
    until([&] {
      if (host.state()==HostState::Drained) return true;
      runtime::PartitionVisitV1 visit;
      assert(host.run(std::span(&visit,1)).status==HostStatus::Ok);
      return false;
    });
    assert(host.finish()==HostStatus::Pending && !lifecycle.exit);
    lifecycle.producer_quiesced=true;
    assert(host.finish()==HostStatus::Ok && lifecycle.exit==HostExit::Drained &&
           !lifecycle.unresolved && allocations==0);
  };
  if (scheduled_trace) {
    run_hosted_strategy(Mode::CreateNew);
    fs::remove_all(dir);
    return 0;
  }
  if (trace && std::string_view(trace)=="strategy_owner") {
    StrategyQuoteEventLoopV1 loop(decision_path,config,reference_path,
        Mode::CreateNew,cut,2);
    assert(loop.enable_fresh_candidates(proof_budget));
    assert(loop.start()==Start::Ready);
    assert(loop.bind_producer() && loop.bind_owner());
    assert(loop.try_submit(first,105)==Submit::Accepted);
    traced_candidate(false,[&] { return take(loop); });
    assert(!loop.stop() && allocations==0);
    fs::remove_all(dir);
    return 0;
  }
  run_hosted_strategy(Mode::CreateNew);
  run_hosted_strategy(Mode::RecoverExisting);
  {
    using HostStatus=runtime::TradingApplicationStatusV1;
    using HostExit=runtime::TradingApplicationExitV1;
    struct FaultReport {
      std::optional<HostExit> exit;
      std::optional<StrategyQuoteUnresolvedV1> unresolved;
    } report;
    const auto faulted_path=dir/"hosted-fault-recovery.gqd";
    unsigned syncs{};
    StrategyQuoteEventLoopV1 faulted(faulted_path,config,reference_path,
        Mode::CreateNew,cut,2,[&](int fd) {
          if (syncs++!=1) return ::fsync(fd);
          errno=EIO;
          return -1;
        });
    runtime::TradingApplicationHostV1 fault_host(1);
    assert(faulted.register_with(fault_host,{&report,
        [](void*) noexcept { return true; },
        [](void* context,HostExit exit,
           std::optional<StrategyQuoteUnresolvedV1> unresolved) noexcept {
          auto& result=*static_cast<FaultReport*>(context);
          result.exit=exit;
          result.unresolved=unresolved;
        }})==HostStatus::Ok);
    assert(fault_host.start()==HostStatus::Ok && faulted.bind_producer());
    assert(faulted.try_submit(first,105)==Submit::Accepted);
    std::optional<StrategyQuoteCompletionV1> unresolved_completion;
    until([&] {
      runtime::PartitionVisitV1 visit;
      assert(fault_host.run(std::span(&visit,1)).status==HostStatus::Ok);
      if (!unresolved_completion) unresolved_completion=faulted.try_take();
      if (unresolved_completion) return true;
      return false;
    });
    assert(unresolved_completion &&
           unresolved_completion->durability==Durability::Unresolved);
    runtime::PartitionVisitV1 fault_visit;
    assert(fault_host.run(std::span(&fault_visit,1)).status==HostStatus::Ok &&
           fault_visit.tick.status==runtime::EventLoopTickStatusV1::Faulted);
    assert(fault_host.request_stop()==HostStatus::Ok &&
           fault_host.state()==runtime::TradingApplicationStateV1::Drained &&
           fault_host.finish()==HostStatus::PartitionFaulted);
    assert(report.exit==HostExit::Faulted && report.unresolved &&
           report.unresolved->first==1 && report.unresolved->last==1);
  }
  {
    StrategyQuoteEventLoopV1 recovered(dir/"hosted-fault-recovery.gqd",
        config,reference_path,Mode::RecoverExisting,cut,2);
    assert(recovered.start()==Start::Ready &&
           recovered.recovered_prefix().size()==1 &&
           recovered.recovered_prefix().front().quote==first);
    assert(recovered.bind_owner() && recovered.bind_producer());
    assert(recovered.try_submit(first,999)==Submit::Accepted);
    const auto replay=take(recovered);
    assert(replay.durability==Durability::Replay &&
           replay.evaluation_time_ns==105 &&
           replay.decision.status==QuoteDecisionStatusV1::ReplayCandidate);
    assert(!recovered.stop());
  }
  {
    using Scheduler=runtime::PartitionSchedulerStatusV1;
    using Tick=runtime::EventLoopTickStatusV1;
    const runtime::PartitionKeyV1 hot_key{source.tenant,source.partition};
    auto cold_config=config;
    ++cold_config.source.partition;
    const runtime::PartitionKeyV1 cold_key{
        cold_config.source.tenant,cold_config.source.partition};
    auto cold_quote=first;
    cold_quote.source=cold_config.source;
    std::atomic<unsigned> hot_syncs{};
    std::atomic<bool> release_hot{};
    StrategyQuoteEventLoopV1 hot(dir/"scheduled-hot.gqd",config,reference_path,
        Mode::CreateNew,cut,2,[&](int fd) {
          if (hot_syncs.fetch_add(1,std::memory_order_release)==1)
            release_hot.wait(false,std::memory_order_acquire);
          return ::fsync(fd);
        });
    unsigned cold_syncs{};
    StrategyQuoteEventLoopV1 cold(dir/"scheduled-cold.gqd",cold_config,
        reference_path,Mode::CreateNew,cut,2,[&](int fd) {
          if (cold_syncs++!=2) return ::fsync(fd);
          errno=EIO;
          return -1;
        });
    runtime::InMemoryPartitionSchedulerV1 scheduler(1);
    assert(hot.register_with(scheduler)==Scheduler::InvalidLoop);
    assert(hot.start()==Start::Ready && cold.start()==Start::Ready);
    assert(hot.bind_producer() && hot.bind_owner());
    assert(cold.bind_producer() && cold.bind_owner());
    Scheduler foreign=Scheduler::Ready;
    std::thread wrong_owner([&] { foreign=hot.register_with(scheduler); });
    wrong_owner.join();
    assert(foreign==Scheduler::WrongThread);
    assert(hot.register_with(scheduler)==Scheduler::Ready);
    assert(cold.register_with(scheduler)==Scheduler::Ready);
    assert(hot.tick().status==Tick::Scheduled && !hot.request_stop());
    const auto run=[&] {
      runtime::PartitionVisitV1 visit;
      measure_allocations=true;
      const auto result=scheduler.run(std::span(&visit,1));
      measure_allocations=false;
      assert(result.status==Scheduler::Ready && result.visited==1);
      return visit;
    };
    assert(hot.try_submit(first,105)==Submit::Accepted);
    assert(run().tick.command==Drain::Drained);
    until([&] { return hot_syncs.load(std::memory_order_acquire)==2; });
    assert(hot.try_submit(first,999)==Submit::Accepted);
    assert(hot.try_submit(second,106)==Submit::Accepted);
    assert(hot.try_submit(third,107)==Submit::Backpressure);
    assert(cold.try_submit(cold_quote,105)==Submit::Accepted);
    assert(scheduler.request_stop(hot_key)==Scheduler::Ready);
    assert(hot.try_submit(third,107)==Submit::Closed);
    bool hot_backpressured=false;
    std::optional<StrategyQuoteCompletionV1> cold_result;
    until([&] {
      const auto visit=run();
      if (visit.key==hot_key) {
        hot_backpressured|=visit.tick.command==Drain::Backpressure;
        assert(!hot.try_take());
        return false;
      }
      assert(visit.key==cold_key);
      if (const auto completion=cold.try_take()) cold_result=completion;
      return hot_backpressured && cold_result.has_value();
    });
    assert(cold_result->durability==Durability::Recorded &&
           cold_result->decision.status==QuoteDecisionStatusV1::Candidate);
    auto failed_quote=cold_quote;
    failed_quote.sequence=2;
    ++failed_quote.exchange_time_ns;
    ++failed_quote.receive_time_ns;
    assert(cold.try_submit(failed_quote,106)==Submit::Accepted);
    cold_result.reset();
    until([&] {
      const auto visit=run();
      if (visit.key==cold_key) cold_result=cold.try_take();
      return cold_result.has_value();
    });
    assert(cold_result->submission_id==2 &&
           cold_result->durability==Durability::Unresolved);
    assert(cold.try_submit(failed_quote,106)==Submit::Faulted);
    release_hot.store(true,std::memory_order_release);
    release_hot.notify_one();
    std::array<StrategyQuoteCompletionV1,3> hot_results{};
    std::size_t count{};
    bool hot_stopped=false,cold_faulted=false;
    until([&] {
      const auto visit=run();
      if (visit.key==hot_key) {
        if (const auto completion=hot.try_take()) {
          assert(count<hot_results.size());
          hot_results[count++]=*completion;
        }
        hot_stopped|=visit.tick.status==Tick::Stopped;
      } else {
        assert(visit.key==cold_key);
        cold_faulted|=visit.tick.status==Tick::Faulted;
      }
      return hot_stopped && cold_faulted;
    });
    assert(count==3 && hot_results[0].submission_id==1 &&
           hot_results[1].submission_id==2 && hot_results[2].submission_id==3);
    assert(hot_results[0].durability==Durability::Recorded &&
           hot_results[0].decision.status==QuoteDecisionStatusV1::Candidate);
    assert(hot_results[1].durability==Durability::Replay &&
           hot_results[1].evaluation_time_ns==105);
    assert(hot_results[2].durability==Durability::Recorded &&
           hot_results[2].decision.status==QuoteDecisionStatusV1::NoSignal);
    assert(!hot.stop() && allocations==0);
    const auto unresolved=cold.stop();
    assert(unresolved && unresolved->first==2 && unresolved->last==2);
  }
  {
    StrategyQuoteEventLoopV1 recovered(dir/"scheduled-hot.gqd",config,reference_path,
        Mode::RecoverExisting,cut,2);
    assert(recovered.start()==Start::Ready);
    const auto prefix=recovered.recovered_prefix();
    assert(prefix.size()==2 && prefix[0].quote==first && prefix[1].quote==second);
    assert(recovered.bind_owner() && recovered.bind_producer());
    auto peer_config=config;
    ++peer_config.source.partition;
    StrategyQuoteEventLoopV1 peer(dir/"scheduled-peer.gqd",peer_config,reference_path,
        Mode::CreateNew,cut,2);
    runtime::InMemoryPartitionSchedulerV1 scheduler(1);
    assert(recovered.register_with(scheduler)==runtime::PartitionSchedulerStatusV1::Ready);
    assert(peer.start()==Start::Ready && peer.bind_owner());
    assert(peer.register_with(scheduler)==runtime::PartitionSchedulerStatusV1::Ready);
    assert(peer.bind_producer());
    assert(recovered.try_submit(first,999)==Submit::Accepted);
    std::optional<StrategyQuoteCompletionV1> replay;
    until([&] {
      runtime::PartitionVisitV1 visit;
      const auto run=scheduler.run(std::span(&visit,1));
      assert(run.visited==1 && run.status==runtime::PartitionSchedulerStatusV1::Ready);
      replay=recovered.try_take();
      return replay.has_value();
    });
    assert(replay->durability==Durability::Replay && replay->evaluation_time_ns==105 &&
           replay->decision.status==QuoteDecisionStatusV1::ReplayCandidate);
    assert(recovered.try_submit(second,106)==Submit::Accepted);
    const auto unresolved=recovered.stop();
    assert(unresolved && unresolved->first==2 && unresolved->last==2);
    auto peer_quote=first;
    peer_quote.source=peer_config.source;
    assert(peer.try_submit(peer_quote,105)==Submit::Accepted);
    bool recovered_faulted=false;
    std::optional<StrategyQuoteCompletionV1> peer_result;
    until([&] {
      runtime::PartitionVisitV1 visit;
      const auto run=scheduler.run(std::span(&visit,1));
      assert(run.visited==1 && run.status==runtime::PartitionSchedulerStatusV1::Ready);
      if (visit.key.partition==source.partition) {
        assert(visit.tick.status==runtime::EventLoopTickStatusV1::Faulted);
        recovered_faulted=true;
      } else {
        assert(visit.key.partition==peer_config.source.partition);
        if (const auto completion=peer.try_take()) peer_result=completion;
      }
      return recovered_faulted && peer_result.has_value();
    });
    assert(peer_result->durability==Durability::Recorded && !peer.stop());
  }
  for (const bool fail_read:{false,true}) {
    // Arm the worker's thread-local probe after the first decision sync.
    // No promotion journal consumes a frame CRC in this configuration.
    ObservedRead reads{};
    unsigned syncs{};
    const auto path=dir/(fail_read ? "read-error.gqd" : "reads.gqd");
    StrategyQuoteEventLoopV1 loop(path,config,reference_path,Mode::CreateNew,cut,2,
        [&](int fd) {
          const int result=::fsync(fd);
          if (++syncs==2) {
            struct stat file{};
            assert(::fstat(fd,&file)==0);
            reads={file.st_dev,file.st_ino};
            if (fail_read) reads.fail_at=file.st_size-1;
            observed_read=&reads;
          }
          return result;
        });
    assert(loop.start()==Start::Ready && loop.bind_owner() && loop.bind_producer());
    assert(loop.try_submit(first,105)==Submit::Accepted);
    const auto result=take(loop);
    if (fail_read) {
      assert(result.durability==Durability::Unresolved && !result.decision.intent &&
             result.decision.reason==QuoteDecisionReasonV1::JournalUnavailable);
      const auto unresolved=loop.stop();
      assert(unresolved && unresolved->first==1 && unresolved->last==1 &&
             reads.fired && reads.bytes==first_prefix_bytes-1);
    } else {
      assert(result.durability==Durability::Recorded && result.decision.intent);
      assert(loop.try_submit(second,106)==Submit::Accepted);
      const auto other=take(loop);
      assert(other.durability==Durability::Recorded &&
             other.decision.status==QuoteDecisionStatusV1::NoSignal);
      assert(!loop.stop());
      // One post-sync scan per record and the second pre-append scan.
      std::fprintf(stderr,"QD1 reads from first decision sync: %zu bytes\n",reads.bytes);
      assert(syncs==3 && reads.bytes==2*first_prefix_bytes+fs::file_size(path));
    }
  }
  {
    StrategyQuoteEventLoopV1 loop(dir/"default.gqd",config,reference_path,
        Mode::CreateNew,cut,2);
    assert(!loop.enable_fresh_candidates(0));
    assert(loop.start()==Start::Ready && !loop.enable_fresh_candidates(proof_budget));
    assert(loop.bind_owner() && loop.bind_producer());
    assert(loop.try_submit(first,105)==Submit::Accepted);
    const auto result=take(loop);
    assert(result.durability==Durability::Recorded && result.decision.intent &&
           result.decision.intent->intent_id==1001 && !result.fresh_candidate);
    assert(!loop.stop());
  }
  {
    StrategyQuoteEventLoopV1 loop(dir/"bounded.gqd",config,reference_path,
        Mode::CreateNew,cut,2);
    assert(loop.enable_fresh_candidates(first_prefix_bytes));
    assert(loop.start()==Start::Ready && loop.bind_owner() && loop.bind_producer());
    assert(loop.try_submit(first,105)==Submit::Accepted);
    const auto first_candidate=take(loop);
    assert(first_candidate.fresh_candidate &&
           first_candidate.fresh_candidate->receipt.prefix_size()==first_prefix_bytes);
    auto next=second;
    next.ask_ticks=first.ask_ticks;
    assert(loop.try_submit(next,106)==Submit::Accepted);
    const auto later_candidate=take(loop);
    assert(later_candidate.durability==Durability::Recorded &&
           later_candidate.decision.intent &&
           later_candidate.decision.intent->intent_id==1002 &&
           !later_candidate.fresh_candidate);
    assert(!loop.stop());
  }
  {
    StrategyQuoteEventLoopV1 loop(decision_path,config,reference_path,
        DecisionJournalOpenModeV1::CreateNew,cut,2);
    assert(loop.enable_fresh_candidates(proof_budget));
    assert(loop.start()==StrategyQuoteStartStatusV1::Ready);
    assert(loop.bind_owner() && loop.bind_producer());
    assert(loop.try_submit(first,105)==runtime::PartitionSubmitStatusV1::Accepted);
    const auto candidate=take(loop);
    assert(candidate.submission_id==1 && candidate.quote_sequence==1);
    assert(candidate.durability==StrategyQuoteDurabilityV1::Recorded);
    assert(candidate.decision.intent && candidate.decision.intent->intent_id==1001);
    assert(candidate.fresh_candidate && candidate.fresh_candidate->candidate_index==0);
    const auto verified=DurableQuoteDecisionV1::read_candidate_prefix(
        decision_path,config,reference_path,candidate.fresh_candidate->receipt);
    assert(verified && verified->record_index==1 && verified->intent.intent_id==1001);
    assert(loop.try_submit(first,999)==runtime::PartitionSubmitStatusV1::Accepted);
    const auto replay=take(loop);
    assert(replay.submission_id==2 && replay.quote_sequence==1);
    assert(replay.durability==StrategyQuoteDurabilityV1::Replay);
    assert(replay.evaluation_time_ns==105);
    assert(replay.decision.status==QuoteDecisionStatusV1::ReplayCandidate &&
           !replay.fresh_candidate);
    assert(loop.try_submit(second,106)==Submit::Accepted);
    const auto no_signal=take(loop);
    assert(no_signal.submission_id==3 && no_signal.durability==Durability::Recorded);
    assert(no_signal.decision.status==QuoteDecisionStatusV1::NoSignal &&
           !no_signal.decision.intent && !no_signal.fresh_candidate);
    assert(!loop.stop());
  }
  const auto durable=bytes(decision_path);
  {
    StrategyQuoteEventLoopV1 loop(decision_path,config,reference_path,
        DecisionJournalOpenModeV1::RecoverExisting,cut,2);
    assert(loop.enable_fresh_candidates(proof_budget));
    assert(loop.start()==StrategyQuoteStartStatusV1::Ready);
    const auto prefix=loop.recovered_prefix();
    assert(prefix.size()==2 && prefix.front().quote==first);
    assert(prefix.front().evaluation_time_ns==105);
    assert(loop.bind_owner() && loop.bind_producer());
    assert(loop.try_submit(first,999)==Submit::Accepted);
    const auto replay=take(loop);
    assert(replay.durability==Durability::Replay && !replay.fresh_candidate);
    assert(!loop.stop());
  }
  assert(durable==bytes(decision_path));
  {
    const auto direct_path=dir/"direct.gqd";
    DurableQuoteDecisionV1 direct(direct_path,config,reference_path,
        Mode::CreateNew,cut);
    assert(direct.evaluate(first,105).status==QuoteDecisionStatusV1::Candidate);
    assert(direct.evaluate(first,999).status==QuoteDecisionStatusV1::ReplayCandidate);
    assert(direct.evaluate(second,106).status==QuoteDecisionStatusV1::NoSignal);
    const auto synchronous=bytes(direct_path);
    const auto header_size=durable.size()/3;
    assert(durable.size()==synchronous.size() && header_size*3==durable.size());
    assert(durable.substr(header_size)==synchronous.substr(header_size));
  }
  {
    std::atomic<unsigned> sync_calls{};
    std::atomic<bool> release{};
    StrategyQuoteEventLoopV1 loop(dir/"backpressure.gqd",config,reference_path,
        Mode::CreateNew,cut,2,[&](int fd) {
          if (sync_calls.fetch_add(1,std::memory_order_release)==1) {
            release.wait(false,std::memory_order_acquire);
          }
          return ::fsync(fd);
        });
    assert(loop.enable_fresh_candidates(proof_budget));
    assert(loop.start()==Start::Ready);
    assert(loop.bind_owner() && loop.bind_producer());
    assert(loop.try_submit(first,105)==Submit::Accepted);
    assert(tick(loop).command==Drain::Drained);
    until([&] { return sync_calls.load(std::memory_order_acquire)==2; });
    assert(loop.try_submit(second,106)==Submit::Accepted);
    assert(loop.try_submit(third,107)==Submit::Accepted);
    assert(loop.try_submit(fourth,108)==Submit::Backpressure);
    assert(loop.request_stop());
    assert(loop.try_submit(fourth,108)==Submit::Closed);
    assert(tick(loop).command==Drain::Backpressure);
    release.store(true,std::memory_order_release);
    release.notify_one();
    until([&] {
      const auto progress=tick(loop);
      if (progress.completions==0) return false;
      assert(progress.completions==1 && progress.command==Drain::Drained);
      return true;
    });
    until([&] { return loop.completion_backpressured(); });
    // A still occupies the output slot after the worker has published B.
    const auto blocked=tick(loop);
    assert(blocked.completions==0 && blocked.command==Drain::Backpressure);
    assert(loop.completion_backpressured());
    assert(sync_calls.load(std::memory_order_acquire)==3);
    const auto a=loop.try_take();
    assert(a && a->submission_id==1 && a->durability==Durability::Recorded &&
           a->decision.intent && !a->fresh_candidate);
    const auto b=take(loop);
    until([&] { return tick(loop).completions==1; });
    assert(loop.tick().status==runtime::EventLoopTickStatusV1::Idle);
    const auto c=loop.try_take();
    assert(b.submission_id==2 && c && c->submission_id==3);
    assert(b.durability==Durability::Recorded && c->durability==Durability::Recorded);
    assert(loop.tick().status==runtime::EventLoopTickStatusV1::Stopped);
    assert(!loop.stop());
  }
  {
    const auto path=dir/"concurrent.gqd";
    constexpr std::uint64_t count=32;
    auto concurrent_config=config;
    concurrent_config.max_sequence=count;
    StrategyQuoteEventLoopV1 loop(path,concurrent_config,reference_path,
        Mode::CreateNew,cut,2);
    assert(loop.enable_fresh_candidates((count+1)*276));
    const auto observation=[&](std::uint64_t id) {
      auto quote=first;
      quote.sequence=id;
      quote.exchange_time_ns+=id;
      quote.receive_time_ns+=id;
      quote.ask_ticks+=id%2==0 ? 2 : 0;
      return quote;
    };
    assert(loop.start()==Start::Ready);
    assert(loop.bind_owner());
    assert(loop.try_submit(first,105)==Submit::WrongThread);
    std::thread producer([&] {
      assert(loop.bind_producer());
      for (std::uint64_t id=1; id<=count; ++id) {
        until([&] {
          const auto status=loop.try_submit(observation(id),105+id);
          assert(status==Submit::Accepted || status==Submit::Backpressure);
          return status==Submit::Accepted;
        });
      }
    });
    for (std::uint64_t id=1; id<=count; ++id) {
      const auto result=take(loop);
      assert(result.submission_id==id && result.quote_sequence==id &&
             result.evaluation_time_ns==105+id);
      assert(result.durability==Durability::Recorded);
      assert(result.decision.intent.has_value()==(id%2!=0));
      assert(result.fresh_candidate.has_value()==(id%2!=0));
      if (result.fresh_candidate)
        assert(result.fresh_candidate->candidate_index==id-1);
    }
    producer.join();
    assert(!loop.stop());
    DurableQuoteDecisionV1 recovered(path,concurrent_config,reference_path,
        Mode::RecoverExisting);
    const auto prefix=recovered.verified_prefix();
    assert(prefix && prefix->size()==count);
    for (std::uint64_t id=1; id<=count; ++id) {
      const auto& record=(*prefix)[id-1];
      assert(record.quote==observation(id) && record.evaluation_time_ns==105+id);
    }
  }
  for (const auto reason : {QuoteDecisionReasonV1::Gap,
                           QuoteDecisionReasonV1::Conflict,
                           QuoteDecisionReasonV1::SourceMismatch}) {
    const auto path=dir/("terminal-"+std::to_string(static_cast<int>(reason)));
    StrategyQuoteEventLoopV1 loop(path,config,reference_path,Mode::CreateNew,cut,2);
    assert(loop.enable_fresh_candidates(proof_budget));
    assert(loop.start()==Start::Ready);
    assert(loop.bind_owner() && loop.bind_producer());
    assert(loop.try_submit(first,105)==Submit::Accepted);
    assert(take(loop).durability==Durability::Recorded);
    auto rejected=third;
    if (reason==QuoteDecisionReasonV1::Conflict) {
      rejected=first;
      --rejected.bid_ticks;
    } else if (reason==QuoteDecisionReasonV1::SourceMismatch) {
      rejected=second;
      ++rejected.source.feed;
    }
    assert(loop.try_submit(rejected,106)==Submit::Accepted);
    assert(loop.try_submit(second,106)==Submit::Accepted);
    const auto terminal=take(loop);
    assert(terminal.durability==Durability::Recorded);
    assert(terminal.decision.reason==reason);
    assert(terminal.decision.status==QuoteDecisionStatusV1::Unavailable &&
           !terminal.fresh_candidate);
    assert(loop.try_submit(second,106)==Submit::Faulted);
    const auto unresolved=loop.stop();
    assert(unresolved && unresolved->first==3 && unresolved->last==3);
    StrategyQuoteEventLoopV1 history(path,config,reference_path,
        Mode::RecoverExisting,cut,2);
    assert(history.start()==Start::HistoryOnly);
    assert(!history.bind_producer() && !history.bind_owner());
    const auto prefix=history.recovered_prefix();
    assert(prefix.size()==2 && prefix.back().quote==rejected &&
           prefix.back().decision.reason==reason);
  }
  {
    unsigned sync_calls{};
    const auto path=dir/"uncertain.gqd";
    StrategyQuoteEventLoopV1 loop(path,config,reference_path,Mode::CreateNew,cut,2,
        [&](int fd) {
          if (++sync_calls==2) { errno=EIO; return -1; }
          return ::fsync(fd);
        });
    assert(loop.enable_fresh_candidates(proof_budget));
    assert(loop.start()==Start::Ready);
    assert(loop.bind_owner() && loop.bind_producer());
    assert(loop.try_submit(first,105)==Submit::Accepted);
    assert(loop.try_submit(second,106)==Submit::Accepted);
    assert(loop.request_stop());
    const auto error=take(loop);
    assert(error.durability==Durability::Unresolved);
    assert(error.decision.reason==QuoteDecisionReasonV1::JournalUnavailable);
    assert(!error.decision.intent && !error.fresh_candidate &&
           loop.try_submit(second,106)==Submit::Faulted);
    assert(loop.tick().status==runtime::EventLoopTickStatusV1::Faulted);
    const auto unresolved=loop.stop();
    assert(unresolved && unresolved->first==1 && unresolved->last==2);
    // The full frame was written before the injected sync failure. Recovery
    // resynchronizes it, after which its actual record resolves the first ID.
    StrategyQuoteEventLoopV1 reopened(path,config,reference_path,
        Mode::RecoverExisting,cut,2);
    assert(reopened.enable_fresh_candidates(proof_budget));
    assert(reopened.start()==Start::Ready);
    const auto prefix=reopened.recovered_prefix();
    assert(prefix.size()==1 && prefix.front().quote==first &&
           prefix.front().evaluation_time_ns==105 && prefix.front().decision.intent &&
           prefix.front().decision.intent->intent_id==1001);
    assert(reopened.bind_owner() && reopened.bind_producer());
    auto fresh=second;
    fresh.ask_ticks=first.ask_ticks;
    assert(reopened.try_submit(fresh,106)==Submit::Accepted);
    const auto next=take(reopened);
    assert(next.quote_sequence==2 && next.evaluation_time_ns==106 &&
           next.durability==Durability::Recorded && next.fresh_candidate &&
           next.fresh_candidate->candidate_index==1);
    assert(!reopened.stop());
  }
  {
    const auto path=dir/"unseen.gqd";
    StrategyQuoteEventLoopV1 loop(path,config,reference_path,Mode::CreateNew,cut,2);
    assert(loop.start()==Start::Ready);
    assert(loop.bind_owner() && loop.bind_producer());
    assert(loop.try_submit(first,105)==Submit::Accepted);
    until([&] { return tick(loop).completions==1; });
    assert(loop.try_submit(second,106)==Submit::Accepted);
    const auto unresolved=loop.stop();
    assert(unresolved && unresolved->first==1 && unresolved->last==2);
    StrategyQuoteEventLoopV1 reopened(path,config,reference_path,
        Mode::RecoverExisting,cut,2);
    assert(reopened.start()==Start::Ready);
    const auto prefix=reopened.recovered_prefix();
    assert(prefix.size()==1 && prefix.front().quote==first &&
           prefix.front().evaluation_time_ns==105);
    assert(reopened.bind_owner() && reopened.bind_producer());
    assert(reopened.try_submit(second,106)==Submit::Accepted);
    assert(take(reopened).durability==Durability::Recorded);
    assert(!reopened.stop());
  }
  {
    StrategyQuoteEventLoopV1 loop(dir/"stale.gqd",config,reference_path,
        Mode::CreateNew,cut,2);
    assert(loop.enable_fresh_candidates(proof_budget));
    assert(loop.start()==Start::Ready);
    assert(loop.bind_owner() && loop.bind_producer());
    auto revised=reference;
    revised.instrument.revision=2;
    assert(catalog.publish(2,revised)==
           market_reference::ReferencePublishStatusV1::Published);
    assert(loop.try_submit(first,105)==Submit::Accepted);
    const auto stale=take(loop);
    assert(stale.durability==Durability::Unresolved && !stale.fresh_candidate);
    assert(stale.decision.reason==QuoteDecisionReasonV1::StaleReference);
    const auto unresolved=loop.stop();
    assert(unresolved && unresolved->first==1 && unresolved->last==1);
    StrategyQuoteEventLoopV1 history(decision_path,config,reference_path,
        Mode::RecoverExisting,cut,2);
    assert(history.start()==Start::HistoryOnly && history.recovered_prefix().size()==2);
  }
  assert(allocations==0);
  std::printf("strategy fixture: input=2 request=1 result=1 output=1, "
      "owner ticks=%zu total_ns=%lld max_ns=%lld allocations=%zu, "
      "worker samples=%zu total_ns=%lld max_ns=%lld "
      "(includes 3 unresolved fault results)\n",
      tick_samples,static_cast<long long>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(total_tick).count()),
      static_cast<long long>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(max_tick).count()),
      allocations,worker_samples,static_cast<long long>(total_worker.count()),
      static_cast<long long>(max_worker.count()));
  fs::remove_all(dir);
}

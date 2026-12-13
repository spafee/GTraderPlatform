#include <gtrader/runtime/trading_application_host_group_v1.hpp>

#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>
#include <utility>

using namespace gtrader::runtime;

namespace {
using Status=TradingApplicationStatusV1;
using State=TradingApplicationStateV1;
using Exit=TradingApplicationExitV1;
using Tick=EventLoopTickStatusV1;
using Submit=PartitionSubmitStatusV1;

template<class Predicate>
void until(Predicate predicate) {
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
  while (!predicate()) {
    assert(std::chrono::steady_clock::now()<deadline);
    std::this_thread::yield();
  }
}

struct Partition {
  const std::uint64_t key;
  InMemoryPartitionExecutorV1 executor;
  InMemoryPartitionEventLoopV1 loop;
  std::thread::id owner{};
  bool prepare_ok{true};
  bool hold_configure{};
  bool hold_prepare{};
  bool hold_release{};
  std::atomic<bool> prepare_entered{},release_prepare{},prepare_finished{};
  std::atomic<bool> configure_entered{},release_configure{};
  std::atomic<bool> release_entered{},release_allowed{};
  const std::atomic<bool>* peer_prepared{};
  TradingApplicationHostV1* configured_host{};
  std::atomic<bool> release_completion{},fault_requested{};
  std::atomic<bool> producer_quiesced{true},waiting_for_producer{};
  std::atomic<std::size_t> committed{},completed{},cleanups{},released{},visits{};
  bool pending{};
  Exit exit{};
  Status configure_result{Status::Ok};

  explicit Partition(std::uint64_t id)
      :key(id),executor(1,key,9,1,2),
       loop(executor,{this,prepare_command,commit},
            std::array{CompletionPortV1{this,poll,drained}}) {}

  TradingApplicationOwnerCallbacksV1 callbacks() noexcept {
    return {this,configure,on_visits,release_configuration};
  }

  Submit submit(std::uint64_t sequence) noexcept {
    return executor.try_submit({sequence,1,key,9,sequence});
  }

  static Status configure(void* context,TradingApplicationHostV1& host) noexcept {
    auto& self=*static_cast<Partition*>(context);
    self.owner=std::this_thread::get_id();
    self.configured_host=&host;
    assert(!HotPathIoScopeV1::active());
    const auto status=host.add(self.loop,{context,prepare,producer_stopped,cleanup});
    assert(host.start()==Status::Busy);
    if (self.hold_configure) {
      self.configure_entered.store(true,std::memory_order_release);
      until([&] { return self.release_configure.load(std::memory_order_acquire); });
    }
    return status==Status::Ok ? self.configure_result : status;
  }

  static bool prepare(void* context) noexcept {
    auto& self=*static_cast<Partition*>(context);
    assert(self.owner==std::this_thread::get_id() && !HotPathIoScopeV1::active());
    self.prepare_entered.store(true,std::memory_order_release);
    if (self.hold_prepare)
      until([&] { return self.release_prepare.load(std::memory_order_acquire); });
    const bool ready=self.prepare_ok && self.loop.bind_owner();
    self.prepare_finished.store(ready,std::memory_order_release);
    return ready;
  }

  static bool producer_stopped(void* context) noexcept {
    auto& self=*static_cast<Partition*>(context);
    const bool quiesced=self.producer_quiesced.load(std::memory_order_acquire);
    if (!quiesced) self.waiting_for_producer.store(true,std::memory_order_release);
    return quiesced;
  }

  static void cleanup(void* context,Exit exit) noexcept {
    auto& self=*static_cast<Partition*>(context);
    assert(self.owner==std::this_thread::get_id() && !HotPathIoScopeV1::active());
    self.exit=exit;
    self.cleanups.fetch_add(1,std::memory_order_release);
  }

  static void release_configuration(void* context) noexcept {
    auto& self=*static_cast<Partition*>(context);
    assert(self.owner==std::this_thread::get_id() && !HotPathIoScopeV1::active());
    if (self.prepare_entered && self.prepare_ok) {
      const auto status=self.loop.tick().status;
      assert(status==Tick::Stopped || status==Tick::Faulted);
    }
    if (self.hold_release) {
      self.release_entered.store(true,std::memory_order_release);
      until([&] { return self.release_allowed.load(std::memory_order_acquire); });
    }
    self.released.fetch_add(1,std::memory_order_release);
  }

  static PartitionPrepareStatusV2 prepare_command(
      void* context,const EventEnvelopeV1&) noexcept {
    assert(HotPathIoScopeV1::active());
    return static_cast<Partition*>(context)->pending ? PartitionPrepareStatusV2::RetryLater
                                                     : PartitionPrepareStatusV2::Ready;
  }

  static void commit(void* context,const EventEnvelopeV1&) noexcept {
    auto& self=*static_cast<Partition*>(context);
    assert(HotPathIoScopeV1::active());
    self.pending=true;
    self.committed.fetch_add(1,std::memory_order_release);
  }

  static CompletionPollStatusV1 poll(void* context) noexcept {
    auto& self=*static_cast<Partition*>(context);
    assert(HotPathIoScopeV1::active());
    if (self.fault_requested.load(std::memory_order_acquire))
      return CompletionPollStatusV1::Fatal;
    if (!self.pending) return CompletionPollStatusV1::Empty;
    if (!self.release_completion.load(std::memory_order_acquire))
      return CompletionPollStatusV1::RetryLater;
    self.pending=false;
    self.completed.fetch_add(1,std::memory_order_release);
    return CompletionPollStatusV1::Consumed;
  }

  static bool drained(void* context) noexcept {
    assert(HotPathIoScopeV1::active());
    return !static_cast<Partition*>(context)->pending;
  }

  static void on_visits(void* context,std::span<const PartitionVisitV1> visits) noexcept {
    auto& self=*static_cast<Partition*>(context);
    assert(HotPathIoScopeV1::active() && self.owner==std::this_thread::get_id());
    assert(visits.size()==1 && visits[0].key==(PartitionKeyV1{1,self.key}));
    assert(self.configured_host->request_stop()==Status::Busy);
    assert(!self.peer_prepared || self.peer_prepared->load(std::memory_order_acquire));
    self.visits.fetch_add(1,std::memory_order_release);
  }
};

template<class Group>
void startup_deadline_preserves_a_configuring_owner(Group& group,Partition& first) {
  if constexpr (requires(Group& candidate,std::chrono::steady_clock::time_point deadline) {
                  candidate.request_start();
                  candidate.finish_start_until(deadline);
                }) {
    first.hold_configure=true;
    assert(group.add_owner(1,first.callbacks())==Status::Ok);
    assert(group.request_start()==Status::Ok);
    until([&] { return first.configure_entered.load(std::memory_order_acquire); });
    assert(group.finish_start_until(std::chrono::steady_clock::now())==Status::Pending);
    assert(group.state()==State::Configuring && !group.accepting_submissions());
    assert(first.owner!=std::thread::id{} && first.configured_host!=nullptr);
    first.release_configure.store(true,std::memory_order_release);
    assert(group.finish_start_until(std::chrono::steady_clock::now()+
        std::chrono::seconds(5))==Status::Ok);
    assert(group.accepting_submissions());
    assert(group.request_stop()==Status::Ok);
    until([&] { return group.finish()==Status::Ok; });
  } else {
    assert(false && "resumable startup deadline API is missing");
  }
}

void duplicate_partition_aborts_before_prepare() {
  Partition first(7),duplicate(7);
  TradingApplicationHostGroupV1 group;
  assert(group.start()==Status::InvalidConfig);
  assert(group.add_owner(0,first.callbacks())==Status::InvalidConfig);
  assert(group.add_owner(1,first.callbacks())==Status::Ok);
  assert(group.add_owner(1,duplicate.callbacks())==Status::Ok);
  assert(group.start()==Status::Duplicate && group.state()==State::Failed);
  assert(first.owner!=std::thread::id{} && duplicate.owner!=first.owner);
  assert(!first.prepare_entered && !duplicate.prepare_entered);
  assert(first.cleanups==0 && duplicate.cleanups==0 && !group.accepting_submissions());
  assert(first.released==1 && duplicate.released==1);
  assert(group.start()==Status::WrongState);
}

template<class Group>
void snapshot_reports_restart_deadline_and_safe_drain(Group& group) {
  if constexpr (requires(Group& candidate,std::chrono::steady_clock::time_point deadline,
                         TradingApplicationOwnerCallbacksV1 callbacks) {
                  candidate.snapshot();
                  candidate.restart_owner_until(0,callbacks,deadline);
                }) {
  Partition first(70),peer(71),replacement(70);
  first.producer_quiesced.store(false,std::memory_order_relaxed);
  replacement.hold_prepare=true;
  replacement.hold_release=true;
  peer.release_completion.store(true,std::memory_order_relaxed);
  assert(group.add_owner(1,first.callbacks())==Status::Ok &&
         group.add_owner(1,peer.callbacks())==Status::Ok);
  const auto configuring=group.snapshot();
  assert(configuring && configuring->stage==TradingApplicationHostGroupStageV1::Configuring &&
         configuring->owner_count==2 &&
         configuring->owners[0].stage==TradingApplicationOwnerStageV1::NotLaunched);
  const auto initial_progress_sequence=configuring->progress_sequence;
  std::atomic<bool> wrong_thread_rejected{};
  std::thread observer([&] { wrong_thread_rejected.store(!group.snapshot(),std::memory_order_release); });
  observer.join();
  assert(wrong_thread_rejected.load(std::memory_order_acquire));

  assert(group.start()==Status::Ok && group.request_owner_stop(0)==Status::Ok);
  const auto peer_ticket=group.owner_submission_ticket(1);
  assert(peer_ticket);
  {
    const auto guard=group.try_begin_submission(*peer_ticket);
    assert(guard);
    const auto guarded=group.snapshot();
    assert(guarded && guarded->owners[1].submission_guards==1 &&
           guarded->progress_sequence>initial_progress_sequence);
  }
  // The callback publishes its flag before host.finish() returns Pending.
  // Wait for the subsequent owner stage publication in both generations.
  const auto await_pending=[&](const Partition& partition) {
    until([&] {
      if (!partition.waiting_for_producer.load(std::memory_order_acquire)) return false;
      const auto snapshot=group.snapshot();
      return snapshot && snapshot->owners[0].stage==
          TradingApplicationOwnerStageV1::ProducerQuiescencePending;
    });
  };
  await_pending(first);
  auto pending=group.snapshot();
  assert(pending && pending->owners[0].stage==
         TradingApplicationOwnerStageV1::ProducerQuiescencePending &&
         pending->owners[0].thread_exited==false);
  assert(group.finish_owner(0)==Status::Pending);
  first.producer_quiesced.store(true,std::memory_order_release);
  until([&] { return group.finish_owner(0)==Status::Ok; });

  const auto visits_before=peer.visits.load(std::memory_order_acquire);
  assert(group.restart_owner_until(0,replacement.callbacks(),
      std::chrono::steady_clock::now())==Status::Pending);
  until([&] { return replacement.prepare_entered.load(std::memory_order_acquire); });
  pending=group.snapshot();
  assert(pending && pending->owners[0].stage==TradingApplicationOwnerStageV1::Preparing &&
         pending->owners[0].restart_phase==TradingApplicationOwnerRestartStageV1::Preparing &&
         !pending->owners[0].thread_exited && !group.owner_submission_ticket(0));
  until([&] { return peer.visits.load(std::memory_order_acquire)>visits_before; });
  replacement.release_prepare.store(true,std::memory_order_release);
  until([&] { return group.finish_owner_restart(0)==Status::Ok; });
  assert(group.owner_submission_ticket(0));

  replacement.producer_quiesced.store(false,std::memory_order_release);
  assert(group.request_stop()==Status::Ok);
  await_pending(replacement);
  assert(group.finish()==Status::Pending);
  pending=group.snapshot();
  assert(pending && pending->stage==TradingApplicationHostGroupStageV1::Quiescing &&
         pending->owners[0].stage==TradingApplicationOwnerStageV1::ProducerQuiescencePending);
  replacement.producer_quiesced.store(true,std::memory_order_release);
  until([&] { return replacement.release_entered.load(std::memory_order_acquire); });
  pending=group.snapshot();
  assert(pending && pending->owners[0].stage==
         TradingApplicationOwnerStageV1::ReleasingConfiguration &&
         !pending->owners[0].thread_exited);
  assert(group.finish()==Status::Pending);
  replacement.release_allowed.store(true,std::memory_order_release);
  until([&] { return group.finish()==Status::Ok; });
  pending=group.snapshot();
  assert(pending && pending->stage==TradingApplicationHostGroupStageV1::Stopped &&
         pending->owners[0].stage==TradingApplicationOwnerStageV1::Exited &&
         pending->owners[0].thread_exited);
  } else {
    assert(false && "lifecycle snapshot and restart deadline API are missing");
  }
}

void peer_prepare_failure_rolls_back_the_group() {
  Partition first(7),failed(8);
  failed.prepare_ok=false;
  TradingApplicationHostGroupV1 group;
  assert(group.add_owner(1,first.callbacks())==Status::Ok);
  assert(group.add_owner(1,failed.callbacks())==Status::Ok);
  assert(group.start()==Status::StartFailed && group.state()==State::Failed);
  assert(!group.owner_has_faulted_partition(0) && !group.owner_has_faulted_partition(1));
  assert(!group.owner_accepting_submissions(0) && !group.owner_accepting_submissions(1));
  assert(first.prepare_entered && failed.prepare_entered && !group.accepting_submissions());
  assert(first.exit==Exit::StartupRollback && failed.exit==Exit::StartupRollback);
  assert(first.cleanups==1 && failed.cleanups==1 && first.released==1 && failed.released==1);
  assert(first.executor.submissions_closed() && failed.executor.submissions_closed());
  assert(!group.owner_result(0) && group.owner_result(1)==Status::StartFailed);
  const auto failed_snapshot=group.snapshot();
  assert(failed_snapshot && failed_snapshot->stage==TradingApplicationHostGroupStageV1::Failed &&
         failed_snapshot->owner_count==2);
  assert(failed_snapshot->owners[0].thread_exited && failed_snapshot->owners[1].thread_exited);
  assert(failed_snapshot->owners[0].prepared==Status::Ok &&
         failed_snapshot->owners[1].prepared==Status::StartFailed);
  assert(failed_snapshot->owners[0].stage==TradingApplicationOwnerStageV1::Exited &&
         failed_snapshot->owners[0].result==Status::Pending);
  assert(failed_snapshot->owners[1].stage==TradingApplicationOwnerStageV1::Failed &&
         failed_snapshot->owners[1].result==Status::StartFailed);
}

void configure_failure_is_terminal_and_visible_after_rollback() {
  Partition failed(9);
  failed.configure_result=Status::InvalidPartition;
  TradingApplicationHostGroupV1 group;
  assert(group.add_owner(1,failed.callbacks())==Status::Ok);
  assert(group.request_start()==Status::Ok);
  until([&] { return failed.owner!=std::thread::id{}; });
  const auto result=group.finish_start_until(std::chrono::steady_clock::now()+
      std::chrono::seconds(1));
  assert(result==Status::InvalidPartition);
  assert(group.state()==State::Failed && failed.released==1);
  assert(group.owner_result(0)==Status::InvalidPartition);
  const auto snapshot=group.snapshot();
  assert(snapshot && snapshot->stage==TradingApplicationHostGroupStageV1::Failed &&
         snapshot->owners[0].stage==TradingApplicationOwnerStageV1::Failed &&
         snapshot->owners[0].configured==Status::InvalidPartition &&
         snapshot->owners[0].result==Status::InvalidPartition &&
         snapshot->owners[0].thread_exited);
}

void pending_configure_callback_is_terminal_and_visible_after_rollback() {
  Partition failed(10);
  failed.configure_result=Status::Pending;
  TradingApplicationHostGroupV1 group;
  assert(group.add_owner(1,failed.callbacks())==Status::Ok);
  assert(group.request_start()==Status::Ok);
  const auto result=group.finish_start_until(std::chrono::steady_clock::now()+
      std::chrono::seconds(1));
  assert(result==Status::StartFailed);
  assert(group.state()==State::Failed && failed.released==1);
  assert(group.owner_result(0)==Status::StartFailed);
  const auto snapshot=group.snapshot();
  assert(snapshot && snapshot->stage==TradingApplicationHostGroupStageV1::Failed &&
         snapshot->owners[0].stage==TradingApplicationOwnerStageV1::Failed &&
         snapshot->owners[0].configured==Status::StartFailed &&
         snapshot->owners[0].result==Status::StartFailed &&
         snapshot->owners[0].thread_exited);
}

void immediate_stop_joins_healthy_owners() {
  Partition first(7),second(8);
  TradingApplicationHostGroupV1 group;
  assert(group.add_owner(1,first.callbacks())==Status::Ok);
  assert(group.add_owner(1,second.callbacks())==Status::Ok);
  assert(group.start()==Status::Ok);
  assert(group.request_stop()==Status::Ok);
  until([&] {
    const auto status=group.finish();
    assert(status==Status::Pending || status==Status::Ok);
    return status==Status::Ok;
  });
  assert(group.state()==State::Stopped);
  assert(group.owner_result(0)==Status::Ok && group.owner_result(1)==Status::Ok);
  assert(first.exit==Exit::Drained && second.exit==Exit::Drained);
  assert(first.cleanups==1 && second.cleanups==1 && !group.accepting_submissions());
}

void stop_waits_for_a_released_producer_to_bind_and_detach(bool stop_owner_first) {
  Partition first(7),second(8);
  first.producer_quiesced.store(false,std::memory_order_relaxed);
  TradingApplicationHostGroupV1 group;
  assert(group.add_owner(1,first.callbacks())==Status::Ok);
  assert(group.add_owner(1,second.callbacks())==Status::Ok);
  assert(group.start()==Status::Ok);

  std::atomic<bool> observed_release{},bind_now{};
  std::thread producer([&] {
    assert(group.owner_accepting_submissions(0));
    observed_release.store(true,std::memory_order_release);
    bind_now.wait(false,std::memory_order_acquire);
    assert(first.executor.bind_producer() && first.submit(1)==Submit::Closed);
    first.producer_quiesced.store(true,std::memory_order_release);
  });
  until([&] { return observed_release.load(std::memory_order_acquire); });
  if (stop_owner_first) {
    assert(group.request_owner_stop(0)==Status::Ok &&
           !group.owner_accepting_submissions(0) && group.owner_accepting_submissions(1));
    until([&] { return first.waiting_for_producer.load(std::memory_order_acquire); });
    assert(group.finish_owner(0)==Status::Pending);
  }
  assert(group.request_stop()==Status::Ok);
  until([&] { return first.waiting_for_producer.load(std::memory_order_acquire); });
  assert(group.finish()==Status::Pending && first.cleanups==0);
  bind_now.store(true,std::memory_order_release);
  bind_now.notify_one();
  producer.join();
  if (stop_owner_first) {
    until([&] {
      const auto status=group.finish_owner(0);
      assert(status==Status::Pending || status==Status::Ok);
      return status==Status::Ok;
    });
    assert(group.state()==State::Quiescing && group.owner_result(0)==Status::Ok);
  }
  until([&] {
    const auto status=group.finish();
    assert(status==Status::Pending || status==Status::Ok);
    return status==Status::Ok;
  });
  assert(group.state()==State::Stopped && first.committed==0 && first.cleanups==1);
}

void stop_waits_for_admitted_submissions(bool group_stop) {
  Partition first(7),peer(8);
  first.release_completion.store(true,std::memory_order_relaxed);
  peer.release_completion.store(true,std::memory_order_relaxed);
  TradingApplicationHostGroupV1 group;
  assert(group.add_owner(1,first.callbacks())==Status::Ok);
  assert(group.add_owner(1,peer.callbacks())==Status::Ok && group.start()==Status::Ok);
  const auto ticket=group.owner_submission_ticket(0);
  const auto peer_ticket=group.owner_submission_ticket(1);
  assert(ticket && peer_ticket);
  auto second_operation=group.try_begin_submission(*ticket);
  assert(second_operation && group.owner_accepting_submissions(*ticket));
  std::atomic<bool> admitted{},submit_now{};
  std::thread producer([&] {
    auto operation=group.try_begin_submission(*ticket);
    assert(operation);
    auto active=std::move(*operation);
    operation.reset();
    admitted.store(true,std::memory_order_release);
    submit_now.wait(false,std::memory_order_acquire);
    assert(first.executor.bind_producer() && first.submit(1)==Submit::Accepted);
  });
  until([&] { return admitted.load(std::memory_order_acquire); });
  assert((group_stop ? group.request_stop() : group.request_owner_stop(0))==Status::Ok);
  assert(!group.try_begin_submission(*ticket) && !group.owner_accepting_submissions(*ticket));
  const auto visits_after_close=first.visits.load(std::memory_order_acquire);
  until([&] { return first.visits.load(std::memory_order_acquire)>visits_after_close; });
  assert(group.finish_owner(0)==Status::Pending && first.cleanups==0);
  if (!group_stop) {
    {
      const auto operation=group.try_begin_submission(*peer_ticket);
      assert(operation && peer.executor.bind_producer() && peer.submit(1)==Submit::Accepted);
    }
    until([&] { return peer.completed.load(std::memory_order_acquire)==1; });
  }
  submit_now.store(true,std::memory_order_release);
  submit_now.notify_one();
  producer.join();
  until([&] { return first.completed.load(std::memory_order_acquire)==1; });
  assert(first.committed==1 && group.finish_owner(0)==Status::Pending && first.cleanups==0);
  second_operation.reset();
  until([&] {
    const auto status=group.finish_owner(0);
    assert(status==Status::Pending || status==Status::Ok);
    return status==Status::Ok;
  });
  assert(first.cleanups==1 && first.exit==Exit::Drained);
  assert(group.request_stop()==Status::Ok);
  until([&] { return group.finish()==Status::Ok; });
}

void drain_and_join_one_owner_while_the_peer_keeps_running() {
  Partition draining(7),peer(8);
  draining.hold_release=true;
  draining.producer_quiesced.store(false,std::memory_order_relaxed);
  peer.release_completion.store(true,std::memory_order_relaxed);
  TradingApplicationHostGroupV1 group;
  assert(group.add_owner(1,draining.callbacks())==Status::Ok);
  assert(group.add_owner(1,peer.callbacks())==Status::Ok);
  assert(!group.owner_accepting_submissions(0) &&
         group.request_owner_stop(0)==Status::WrongState &&
         group.finish_owner(0)==Status::WrongState);
  assert(group.start()==Status::Ok && group.owner_accepting_submissions(0) &&
         group.owner_accepting_submissions(1) && !group.owner_accepting_submissions(2));
  assert(group.request_owner_stop(2)==Status::InvalidConfig &&
         group.finish_owner(2)==Status::InvalidConfig &&
         group.finish_owner(0)==Status::WrongState);
  std::thread observer([&] {
    assert(group.owner_accepting_submissions(0));
    assert(group.request_owner_stop(0)==Status::WrongThread &&
           group.finish_owner(0)==Status::WrongThread);
  });
  observer.join();

  assert(draining.executor.bind_producer() && peer.executor.bind_producer());
  assert(draining.submit(1)==Submit::Accepted);
  until([&] { return draining.committed.load(std::memory_order_acquire)==1; });
  assert(group.request_owner_stop(0)==Status::Ok);
  assert(group.state()==State::Running && group.accepting_submissions() &&
         !group.owner_accepting_submissions(0) && group.owner_accepting_submissions(1));
  until([&] { return draining.executor.submissions_closed(); });
  assert(draining.submit(2)==Submit::Closed && group.finish_owner(0)==Status::Pending);

  assert(peer.submit(1)==Submit::Accepted);
  until([&] { return peer.completed.load(std::memory_order_acquire)==1; });
  assert(draining.completed==0 && draining.cleanups==0);
  draining.release_completion.store(true,std::memory_order_release);
  until([&] { return draining.waiting_for_producer.load(std::memory_order_acquire); });
  assert(draining.completed==1 && group.finish_owner(0)==Status::Pending &&
         !group.owner_result(0) && draining.cleanups==0);
  draining.producer_quiesced.store(true,std::memory_order_release);
  until([&] { return draining.release_entered.load(std::memory_order_acquire); });
  assert(draining.cleanups==1 && draining.released==0 &&
         group.finish_owner(0)==Status::Pending && group.owner_accepting_submissions(1));
  draining.release_allowed.store(true,std::memory_order_release);
  until([&] { return draining.released.load(std::memory_order_acquire)==1; });
  assert(!group.owner_result(0));
  until([&] {
    const auto status=group.finish_owner(0);
    assert(status==Status::Pending || status==Status::Ok);
    return status==Status::Ok;
  });
  assert(group.owner_result(0)==Status::Ok && draining.exit==Exit::Drained &&
         draining.cleanups==1 && group.finish_owner(0)==Status::Ok &&
         group.request_owner_stop(0)==Status::Ok);
  assert(group.state()==State::Running && group.owner_accepting_submissions(1) &&
         !group.owner_result(1) && peer.submit(2)==Submit::Accepted);
  until([&] { return peer.completed.load(std::memory_order_acquire)==2; });
  assert(group.request_stop()==Status::Ok && !group.accepting_submissions() &&
         !group.owner_accepting_submissions(1));
  until([&] {
    const auto status=group.finish();
    assert(status==Status::Pending || status==Status::Ok);
    return status==Status::Ok;
  });
  assert(group.state()==State::Stopped && group.owner_result(0)==Status::Ok &&
         group.owner_result(1)==Status::Ok && draining.released==1 && peer.released==1);
}

void release_and_shutdown_across_two_owners() {
  Partition healthy(7),faulted(8);
  faulted.hold_prepare=true;
  healthy.peer_prepared=&faulted.prepare_finished;
  faulted.peer_prepared=&healthy.prepare_finished;
  faulted.producer_quiesced.store(false,std::memory_order_relaxed);
  TradingApplicationHostGroupV1 group;
  assert(group.add_owner(1,healthy.callbacks())==Status::Ok);
  assert(group.add_owner(1,faulted.callbacks())==Status::Ok);
  assert(!group.owner_has_faulted_partition(0));
  std::thread observer([&] {
    assert(group.start()==Status::WrongThread && !group.state() &&
           !group.owner_has_faulted_partition(0));
    until([&] {
      return healthy.prepare_entered.load(std::memory_order_acquire) &&
             faulted.prepare_entered.load(std::memory_order_acquire);
    });
    assert(!group.accepting_submissions() && !group.owner_accepting_submissions(0) &&
           !group.owner_accepting_submissions(1));
    faulted.release_prepare.store(true,std::memory_order_release);
  });
  assert(group.start()==Status::Ok && group.accepting_submissions());
  assert(group.owner_has_faulted_partition(0)==false &&
         group.owner_has_faulted_partition(1)==false &&
         !group.owner_has_faulted_partition(2));
  observer.join();
  assert(healthy.owner!=faulted.owner && healthy.owner!=std::this_thread::get_id());
  assert(faulted.owner!=std::this_thread::get_id() && healthy.executor.bind_producer());

  std::atomic<bool> detach{};
  std::thread producer([&] {
    assert(!group.owner_has_faulted_partition(0));
    assert(group.accepting_submissions() && faulted.executor.bind_producer());
    assert(faulted.submit(1)==Submit::Accepted);
    detach.wait(false,std::memory_order_acquire);
    faulted.producer_quiesced.store(true,std::memory_order_release);
  });
  until([&] { return faulted.committed.load(std::memory_order_acquire)==1; });
  faulted.fault_requested.store(true,std::memory_order_release);
  until([&] { return group.owner_has_faulted_partition(1)==true; });
  assert(group.state()==State::Running && group.accepting_submissions() &&
         group.owner_has_faulted_partition(0)==false && !group.owner_result(1));
  assert(healthy.submit(1)==Submit::Accepted);
  until([&] { return healthy.committed.load(std::memory_order_acquire)==1; });
  assert(group.request_stop()==Status::Ok && !group.accepting_submissions());
  assert(group.finish()==Status::Pending && !group.owner_result(0));
  assert(group.owner_has_faulted_partition(1)==true);
  healthy.release_completion.store(true,std::memory_order_release);
  until([&] { return healthy.cleanups.load(std::memory_order_acquire)==1; });
  assert(healthy.completed==1 && faulted.completed==0 && faulted.cleanups==0);
  assert(group.finish()==Status::Pending);
  detach.store(true,std::memory_order_release);
  detach.notify_one();
  producer.join();
  until([&] {
    const auto status=group.finish();
    assert(status==Status::Pending || status==Status::PartitionFaulted);
    return status==Status::PartitionFaulted;
  });
  assert(group.state()==State::Failed && group.owner_result(0)==Status::Ok &&
         group.owner_result(1)==Status::PartitionFaulted && !group.owner_result(2));
  assert(group.owner_has_faulted_partition(0)==false &&
         group.owner_has_faulted_partition(1)==true);
  assert(healthy.exit==Exit::Drained && faulted.exit==Exit::Faulted && faulted.cleanups==1);
  assert(healthy.released==1 && faulted.released==1);
}

void restart_keeps_partition_assignment_and_invalidates_old_admission() {
  Partition first(7),peer(8),wrong_key(8),failed(7),replacement(7),latest(7),before_stop(7);
  failed.prepare_ok=false;
  replacement.hold_prepare=true;
  peer.release_completion.store(true,std::memory_order_relaxed);
  replacement.release_completion.store(true,std::memory_order_relaxed);
  TradingApplicationHostGroupV1 group;
  assert(group.add_owner(1,first.callbacks())==Status::Ok);
  assert(group.add_owner(1,peer.callbacks())==Status::Ok);
  assert(!group.owner_submission_ticket(0));
  assert(group.start()==Status::Ok);
  const auto first_ticket=group.owner_submission_ticket(0);
  const auto peer_ticket=group.owner_submission_ticket(1);
  assert(first_ticket && peer_ticket && !group.owner_submission_ticket(2));
  assert(group.owner_accepting_submissions(*first_ticket) &&
         group.owner_accepting_submissions(*peer_ticket));
  assert(group.restart_owner(0,replacement.callbacks())==Status::WrongState);
  first.fault_requested.store(true,std::memory_order_release);
  until([&] { return group.owner_has_faulted_partition(0)==true; });
  assert(group.request_owner_stop(0)==Status::Ok);
  until([&] {
    const auto status=group.finish_owner(0);
    assert(status==Status::Pending || status==Status::PartitionFaulted);
    return status==Status::PartitionFaulted;
  });
  assert(group.owner_result(0)==Status::PartitionFaulted && !group.owner_submission_ticket(0));
  assert(!group.owner_accepting_submissions(*first_ticket) &&
         group.owner_accepting_submissions(*peer_ticket));

  assert(group.restart_owner(0,wrong_key.callbacks())==Status::InvalidPartition);
  assert(!wrong_key.prepare_entered && wrong_key.released==1 && !group.owner_submission_ticket(0));
  assert(group.restart_owner(0,failed.callbacks())==Status::StartFailed &&
         failed.cleanups==1 && failed.exit==Exit::StartupRollback && failed.released==1);
  assert(group.owner_result(0)==Status::PartitionFaulted &&
         group.owner_accepting_submissions(*peer_ticket) && !group.owner_submission_ticket(0));

  assert(group.request_owner_restart(0,replacement.callbacks())==Status::Ok);
  until([&] { return replacement.prepare_entered.load(std::memory_order_acquire); });
  assert(group.finish_owner_restart(0)==Status::Pending &&
         group.request_owner_restart(0,latest.callbacks())==Status::WrongState &&
         !group.try_begin_submission(*first_ticket) && !group.owner_submission_ticket(0));
  std::thread observer([&] {
    assert(group.finish_owner_restart(0)==Status::WrongThread && !group.owner_submission_ticket(1));
  });
  observer.join();
  {
    const auto operation=group.try_begin_submission(*peer_ticket);
    assert(operation && peer.executor.bind_producer() && peer.submit(1)==Submit::Accepted);
  }
  until([&] { return peer.completed.load(std::memory_order_acquire)==1; });
  assert(group.finish_owner_restart(0)==Status::Pending && replacement.visits==0);
  replacement.release_prepare.store(true,std::memory_order_release);
  until([&] {
    const auto status=group.finish_owner_restart(0);
    assert(status==Status::Pending || status==Status::Ok);
    return status==Status::Ok;
  });
  const auto second_ticket=group.owner_submission_ticket(0);
  assert(second_ticket && group.owner_accepting_submissions(*second_ticket) &&
         !group.owner_accepting_submissions(*first_ticket) && !group.owner_accepting_submissions(0));
  {
    const auto operation=group.try_begin_submission(*second_ticket);
    assert(operation && !group.try_begin_submission(*first_ticket) &&
           group.finish_owner(0)==Status::WrongState && replacement.executor.bind_producer() &&
           replacement.submit(1)==Submit::Accepted);
  }
  until([&] { return replacement.completed.load(std::memory_order_acquire)==1; });
  assert(group.request_owner_stop(0)==Status::Ok);
  until([&] {
    const auto status=group.finish_owner(0);
    assert(status==Status::Pending || status==Status::Ok);
    return status==Status::Ok;
  });
  assert(group.restart_owner(0,latest.callbacks())==Status::Ok);
  const auto latest_ticket=group.owner_submission_ticket(0);
  assert(latest_ticket && group.owner_accepting_submissions(*latest_ticket) &&
         !group.owner_accepting_submissions(*first_ticket) &&
         !group.owner_accepting_submissions(*second_ticket));
  assert(group.request_owner_stop(0)==Status::Ok &&
         !group.owner_accepting_submissions(*latest_ticket) &&
         group.owner_accepting_submissions(*peer_ticket));
  assert(peer.submit(2)==Submit::Accepted);
  until([&] { return peer.completed.load(std::memory_order_acquire)==2; });
  until([&] {
    const auto status=group.finish_owner(0);
    assert(status==Status::Pending || status==Status::Ok);
    return status==Status::Ok;
  });
  assert(group.restart_owner(0,before_stop.callbacks())==Status::Ok);
  assert(group.request_stop()==Status::Ok && !group.owner_accepting_submissions(*latest_ticket) &&
         !group.owner_accepting_submissions(*peer_ticket));
  until([&] {
    const auto status=group.finish();
    assert(status==Status::Pending || status==Status::PartitionFaulted);
    return status==Status::PartitionFaulted;
  });
  assert(group.state()==State::Failed && group.owner_has_faulted_partition(0)==true &&
         group.owner_result(0)==Status::Ok && group.owner_result(1)==Status::Ok);
}

void stop_cancels_a_pending_restart(bool group_stop) {
  Partition first(7),peer(8),cancelled(7),replacement(7);
  cancelled.hold_prepare=true;
  cancelled.hold_release=true;
  peer.release_completion.store(true,std::memory_order_relaxed);
  TradingApplicationHostGroupV1 group;
  assert(group.add_owner(1,first.callbacks())==Status::Ok &&
         group.add_owner(1,peer.callbacks())==Status::Ok && group.start()==Status::Ok);
  const auto old_ticket=group.owner_submission_ticket(0);
  const auto peer_ticket=group.owner_submission_ticket(1);
  assert(old_ticket && peer_ticket && group.request_owner_stop(0)==Status::Ok);
  until([&] { return group.finish_owner(0)==Status::Ok; });
  assert(group.request_owner_restart(0,cancelled.callbacks())==Status::Ok);
  until([&] { return cancelled.prepare_entered.load(std::memory_order_acquire); });
  assert(group.finish_owner_restart(0)==Status::Pending &&
         group.finish_owner(0)==Status::Pending && !group.owner_submission_ticket(0));
  assert((group_stop ? group.request_stop() : group.request_owner_stop(0))==Status::Ok);
  assert(group.finish_owner_restart(0)==Status::Pending && !group.try_begin_submission(*old_ticket));
  if (group_stop) {
    until([&] { return group.finish_owner(1)==Status::Ok; });
    assert(group.finish()==Status::Pending);
  } else {
    {
      const auto operation=group.try_begin_submission(*peer_ticket);
      assert(operation && peer.executor.bind_producer() && peer.submit(1)==Submit::Accepted);
    }
    until([&] { return peer.completed.load(std::memory_order_acquire)==1; });
  }
  cancelled.release_prepare.store(true,std::memory_order_release);
  until([&] { return cancelled.release_entered.load(std::memory_order_acquire); });
  assert(cancelled.cleanups==1 && cancelled.exit==Exit::StartupRollback &&
         cancelled.visits==0 && !group.owner_submission_ticket(0));
  assert(group.finish_owner_restart(0)==Status::Pending && group.finish_owner(0)==Status::Pending);
  if (group_stop) assert(group.finish()==Status::Pending);
  cancelled.release_allowed.store(true,std::memory_order_release);
  if (group_stop) {
    until([&] {
      const auto status=group.finish();
      assert(status==Status::Pending || status==Status::Ok);
      return status==Status::Ok;
    });
    assert(group.finish_owner_restart(0)==Status::WrongState);
  } else {
    until([&] {
      const auto status=group.finish_owner_restart(0);
      assert(status==Status::Pending || status==Status::Cancelled);
      return status==Status::Cancelled;
    });
  }
  assert(cancelled.released==1 && group.owner_result(0)==Status::Ok);
  if (!group_stop) {
    assert(group.restart_owner(0,replacement.callbacks())==Status::Ok);
    const auto current=group.owner_submission_ticket(0);
    assert(current && group.try_begin_submission(*current) && !group.try_begin_submission(*old_ticket));
    assert(group.request_stop()==Status::Ok);
    until([&] { return group.finish()==Status::Ok; });
  }
}

void tickets_stay_closed_when_a_group_is_recreated_at_the_same_address() {
  Partition first(7),replacement(7);
  std::optional<TradingApplicationHostGroupV1> slot;
  slot.emplace();
  const auto* address=&*slot;
  assert(slot->add_owner(1,first.callbacks())==Status::Ok && slot->start()==Status::Ok);
  const auto old_ticket=slot->owner_submission_ticket(0);
  assert(old_ticket && slot->owner_accepting_submissions(*old_ticket));
  assert(slot->request_stop()==Status::Ok);
  until([&] { return slot->finish()==Status::Ok; });
  slot.reset();

  slot.emplace();
  assert(&*slot==address);
  assert(slot->add_owner(1,replacement.callbacks())==Status::Ok && slot->start()==Status::Ok);
  const auto new_ticket=slot->owner_submission_ticket(0);
  assert(new_ticket && slot->owner_accepting_submissions(*new_ticket) &&
         !slot->owner_accepting_submissions(*old_ticket) && !slot->try_begin_submission(*old_ticket));
  assert(slot->request_stop()==Status::Ok);
  until([&] { return slot->finish()==Status::Ok; });
}
}

int main() {
  {
    Partition first(70);
    TradingApplicationHostGroupV1 group;
    startup_deadline_preserves_a_configuring_owner(group,first);
  }
  {
    TradingApplicationHostGroupV1 group;
    snapshot_reports_restart_deadline_and_safe_drain(group);
  }
  duplicate_partition_aborts_before_prepare();
  configure_failure_is_terminal_and_visible_after_rollback();
  pending_configure_callback_is_terminal_and_visible_after_rollback();
  peer_prepare_failure_rolls_back_the_group();
  immediate_stop_joins_healthy_owners();
  stop_waits_for_a_released_producer_to_bind_and_detach(false);
  stop_waits_for_a_released_producer_to_bind_and_detach(true);
  stop_waits_for_admitted_submissions(false);
  stop_waits_for_admitted_submissions(true);
  drain_and_join_one_owner_while_the_peer_keeps_running();
  release_and_shutdown_across_two_owners();
  restart_keeps_partition_assignment_and_invalidates_old_admission();
  stop_cancels_a_pending_restart(false);
  stop_cancels_a_pending_restart(true);
  tickets_stay_closed_when_a_group_is_recreated_at_the_same_address();
}

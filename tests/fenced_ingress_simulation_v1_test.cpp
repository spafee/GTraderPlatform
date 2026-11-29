#include <gtrader/ingress_fencing_sim/fenced_ingress_simulation_v1.hpp>

#include <cassert>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <thread>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace gtrader;

namespace {
struct TempDirectory {
  std::filesystem::path path;
  TempDirectory() {
    char pattern[]="/tmp/gtrader-fenced-ingress-XXXXXX";
    const auto created=::mkdtemp(pattern);
    assert(created);
    path=std::filesystem::canonical(created);
  }
  ~TempDirectory() { std::filesystem::remove_all(path); }
};

constexpr execution::IngressStreamV1 stream{1,90,7,42};
constexpr runtime::SimulatedFenceScopeV1 scope{1,90,7};

execution::TradeReportV1 report(std::uint64_t seq=10) {
  return {{1,1,7,90,seq,800,700,1},500,101,3,10,4001,7,99,
          contracts::Side::Buy,4,12345};
}

runtime::SimulatedFenceSourceBindingV1 binding(
    const execution::ExecutionIngressJournal& journal) {
  const auto identity=journal.file_identity();
  assert(identity);
  return {scope,stream.tenant_id,stream.producer_id,stream.partition_key,
          stream.epoch,journal.path(),identity->device,identity->inode,10};
}

void one_report_replay_conflict_and_stale_owner() {
  TempDirectory temp;
  execution::ExecutionIngressJournal journal(temp.path/"ingress.wal",stream);
  assert(journal.healthy());
  runtime::SimulatedEpochFenceV1 authority(temp.path/"authority.log",scope,
      runtime::SimulatedFenceOpenV1::CreateNew);
  ingress_fencing_sim::FencedIngressSimulationV1 adapter(authority,journal,
                                                          binding(journal));
  const auto token=adapter.grant(11);
  assert(token && token->term==1);
  const auto exact=report();
  assert(adapter.commit(*token,exact)==runtime::SimulatedFenceSubmitV1::Applied);
  const auto cut=journal.validated_wal_cut();
  assert(cut && journal.ledger().size()==0);
  assert(adapter.commit(*token,exact)==runtime::SimulatedFenceSubmitV1::Replay);
  assert(journal.validated_wal_cut()==cut && journal.ledger().size()==0);
  auto changed=exact; changed.price_ticks++;
  assert(adapter.commit(*token,changed)==runtime::SimulatedFenceSubmitV1::Conflict);
  assert(journal.validated_wal_cut()==cut);
  const auto newer=adapter.grant(12);
  assert(newer && newer->term==2);
  assert(adapter.commit(*token,exact)==runtime::SimulatedFenceSubmitV1::Fenced);
  assert(adapter.commit(*newer,exact)==runtime::SimulatedFenceSubmitV1::Replay);
  assert(journal.validated_wal_cut()==cut && journal.ledger().size()==0);
  assert(journal.apply_committed().ack==execution::AckLevel::BusinessApplied);
  assert(journal.ledger().size()==1);
  assert(adapter.commit(*newer,exact)==runtime::SimulatedFenceSubmitV1::Replay);
}

void invalid_source_or_sequence_has_no_ingress_side_effect() {
  TempDirectory temp;
  execution::ExecutionIngressJournal journal(temp.path/"ingress.wal",stream);
  runtime::SimulatedEpochFenceV1 authority(temp.path/"authority.log",scope,
      runtime::SimulatedFenceOpenV1::CreateNew);
  auto wrong=binding(journal);
  ++wrong.source_epoch;
  ingress_fencing_sim::FencedIngressSimulationV1 mismatched(authority,journal,
                                                             wrong);
  assert(!mismatched.grant(11));
  wrong=binding(journal); ++wrong.producer_id;
  ingress_fencing_sim::FencedIngressSimulationV1 wrong_stream(authority,journal,
                                                               wrong);
  assert(!wrong_stream.grant(11));
  wrong=binding(journal); ++wrong.scope.partition_key;
  ingress_fencing_sim::FencedIngressSimulationV1 wrong_scope(authority,journal,
                                                              wrong);
  assert(!wrong_scope.grant(11));
  wrong=binding(journal); wrong.wal_path=temp.path/"other.wal";
  ingress_fencing_sim::FencedIngressSimulationV1 wrong_path(authority,journal,
                                                             wrong);
  assert(!wrong_path.grant(11));
  wrong=binding(journal); ++wrong.wal_inode;
  ingress_fencing_sim::FencedIngressSimulationV1 wrong_file(authority,journal,
                                                             wrong);
  assert(!wrong_file.grant(11));
  ingress_fencing_sim::FencedIngressSimulationV1 adapter(authority,journal,
                                                          binding(journal));
  const auto token=adapter.grant(11);
  assert(token);
  wrong=binding(journal); wrong.first_producer_sequence=11;
  ingress_fencing_sim::FencedIngressSimulationV1 altered_first(authority,journal,
                                                                wrong);
  assert(altered_first.commit(*token,report(11))==
         runtime::SimulatedFenceSubmitV1::Unavailable);
  assert(journal.last_durable_sequence()==0 &&
         authority.snapshot()->effect_count==0);
  assert(adapter.commit(*token,report(12))==
         runtime::SimulatedFenceSubmitV1::Unavailable);
  assert(journal.last_durable_sequence()==0 &&
         !std::filesystem::exists(temp.path/"ingress.wal.gap"));
}

void wal_only_report_is_reconciled_without_second_fact() {
  TempDirectory temp;
  execution::ExecutionIngressJournal journal(temp.path/"ingress.wal",stream);
  runtime::SimulatedEpochFenceV1 authority(temp.path/"authority.log",scope,
      runtime::SimulatedFenceOpenV1::CreateNew);
  ingress_fencing_sim::FencedIngressSimulationV1 adapter(authority,journal,
                                                          binding(journal));
  const auto token=adapter.grant(11);
  assert(token);
  const auto exact=report();
  assert(journal.commit_durable(exact).ack==execution::AckLevel::DurableCommitted);
  const auto cut=journal.validated_wal_cut();
  assert(cut && authority.snapshot()->effect_count==0);
  assert(adapter.commit(*token,exact)==runtime::SimulatedFenceSubmitV1::Applied);
  assert(journal.validated_wal_cut()==cut &&
         authority.snapshot()->effect_count==1 && journal.ledger().size()==0);
  assert(adapter.commit(*token,exact)==runtime::SimulatedFenceSubmitV1::Replay);
}

void ingress_sync_failure_has_no_success_effect() {
  TempDirectory temp;
  int sync_calls{};
  execution::ExecutionIngressJournal journal(temp.path/"ingress.wal",stream,
      [&](int) { ++sync_calls; errno=EIO; return -1; });
  runtime::SimulatedEpochFenceV1 authority(temp.path/"authority.log",scope,
      runtime::SimulatedFenceOpenV1::CreateNew);
  ingress_fencing_sim::FencedIngressSimulationV1 adapter(authority,journal,
                                                          binding(journal));
  const auto token=adapter.grant(11);
  assert(token);
  assert(adapter.commit(*token,report())==
         runtime::SimulatedFenceSubmitV1::Unavailable);
  assert(sync_calls==1 && !journal.healthy() &&
         authority.snapshot()->effect_count==0);
}

void uncertain_simulator_sync_reconciles_exact_report_after_restart() {
  TempDirectory temp;
  const auto wal=temp.path/"ingress.wal";
  const auto log=temp.path/"authority.log";
  runtime::SimulatedFenceSourceBindingV1 source;
  {
    execution::ExecutionIngressJournal journal(wal,stream);
    source=binding(journal);
    runtime::SimulatedEpochFenceV1 initial(log,scope,
        runtime::SimulatedFenceOpenV1::CreateNew);
    ingress_fencing_sim::FencedIngressSimulationV1 initial_adapter(initial,
                                                                    journal,source);
    const auto token=initial_adapter.grant(11);
    assert(token);
    int sync_calls{};
    runtime::SimulatedEpochFenceV1 uncertain(log,scope,
        runtime::SimulatedFenceOpenV1::RecoverExisting,
        [&](int) { ++sync_calls; errno=EIO; return -1; });
    assert(uncertain.healthy());
    ingress_fencing_sim::FencedIngressSimulationV1 adapter(uncertain,journal,
                                                            source);
    assert(adapter.commit(*token,report())==
           runtime::SimulatedFenceSubmitV1::Unavailable);
    assert(sync_calls==1 && !uncertain.healthy() &&
           journal.durable_report_matches(report()) &&
           journal.ledger().size()==0);
  }
  execution::ExecutionIngressJournal recovered(wal,stream,{},
      execution::IngressOpenMode::RecoverExisting,
      execution::IngressFileIdentityV1{source.wal_device,source.wal_inode});
  runtime::SimulatedEpochFenceV1 authority(log,scope,
      runtime::SimulatedFenceOpenV1::RecoverExisting);
  assert(recovered.healthy() && authority.healthy());
  ingress_fencing_sim::FencedIngressSimulationV1 adapter(authority,recovered,
                                                          source);
  const auto successor=adapter.grant(12);
  assert(successor && successor->term==2);
  assert(adapter.commit(*successor,report())==
         runtime::SimulatedFenceSubmitV1::Replay);
  assert(authority.snapshot()->effect_count==1 &&
         recovered.ledger().size()==1 &&
         recovered.durable_report_matches(report()));
}

void replaced_or_truncated_wal_cannot_replay_effect() {
  for (int fault=0;fault<2;++fault) {
    TempDirectory temp;
    const auto wal=temp.path/"ingress.wal";
    execution::ExecutionIngressJournal journal(wal,stream);
    runtime::SimulatedEpochFenceV1 authority(temp.path/"authority.log",scope,
        runtime::SimulatedFenceOpenV1::CreateNew);
    ingress_fencing_sim::FencedIngressSimulationV1 adapter(authority,journal,
                                                            binding(journal));
    const auto token=adapter.grant(11);
    assert(token && adapter.commit(*token,report())==
                        runtime::SimulatedFenceSubmitV1::Applied);
    if (fault==0) {
      std::filesystem::rename(wal,temp.path/"old.wal");
      std::filesystem::copy_file(temp.path/"old.wal",wal);
    } else {
      std::filesystem::resize_file(wal,0);
    }
    assert(adapter.commit(*token,report())==
           runtime::SimulatedFenceSubmitV1::Unavailable);
    assert(authority.snapshot()->effect_count==1 &&
           journal.ledger().size()==0);
  }
}

void callback_to_effect_replacement_has_no_ack_or_effect() {
  TempDirectory temp;
  const auto wal=temp.path/"ingress.wal";
  const auto log=temp.path/"authority.log";
  runtime::SimulatedFenceSourceBindingV1 source;
  {
    execution::ExecutionIngressJournal journal(wal,stream);
    source=binding(journal);
    runtime::SimulatedEpochFenceV1 authority(log,scope,
        runtime::SimulatedFenceOpenV1::CreateNew);
    ingress_fencing_sim::FencedIngressSimulationV1 adapter(authority,journal,
        source,[&] { std::filesystem::rename(wal,temp.path/"moved.wal"); });
    const auto token=adapter.grant(11);
    assert(token);
    assert(adapter.commit(*token,report())==
           runtime::SimulatedFenceSubmitV1::Unavailable);
    assert(authority.snapshot()->effect_count==0 &&
           journal.ledger().size()==0);
    std::filesystem::rename(temp.path/"moved.wal",wal);
    assert(journal.durable_report_matches(report()));
    assert(adapter.commit(*token,report())==
           runtime::SimulatedFenceSubmitV1::Unavailable);
  }
  execution::ExecutionIngressJournal recovered(wal,stream,{},
      execution::IngressOpenMode::RecoverExisting,
      execution::IngressFileIdentityV1{source.wal_device,source.wal_inode});
  runtime::SimulatedEpochFenceV1 authority(log,scope,
      runtime::SimulatedFenceOpenV1::RecoverExisting);
  ingress_fencing_sim::FencedIngressSimulationV1 adapter(authority,recovered,
                                                          source);
  const auto next=adapter.grant(12);
  assert(next && next->term==2);
  assert(adapter.commit(*next,report())==runtime::SimulatedFenceSubmitV1::Applied);
  assert(authority.snapshot()->effect_count==1 && recovered.ledger().size()==1 &&
         recovered.durable_report_matches(report()));
}

void successor_waits_for_callback_effect_order() {
  TempDirectory temp;
  execution::ExecutionIngressJournal journal(temp.path/"ingress.wal",stream);
  const auto source=binding(journal);
  runtime::SimulatedEpochFenceV1 old_authority(temp.path/"authority.log",scope,
      runtime::SimulatedFenceOpenV1::CreateNew);
  runtime::SimulatedEpochFenceV1 new_authority(temp.path/"authority.log",scope,
      runtime::SimulatedFenceOpenV1::RecoverExisting);
  std::atomic<bool> paused{false},release{false},grant_started{false};
  ingress_fencing_sim::FencedIngressSimulationV1 old_adapter(old_authority,
      journal,source,[&] {
        paused=true;
        while (!release) std::this_thread::yield();
      });
  ingress_fencing_sim::FencedIngressSimulationV1 new_adapter(new_authority,
                                                               journal,source);
  const auto old=old_adapter.grant(11);
  assert(old);
  runtime::SimulatedFenceSubmitV1 outcome{};
  std::thread writer([&] { outcome=old_adapter.commit(*old,report()); });
  while (!paused) std::this_thread::yield();
  std::optional<runtime::SimulatedFenceTokenV1> next;
  std::thread successor([&] {
    grant_started=true;
    next=new_adapter.grant(12);
  });
  while (!grant_started) std::this_thread::yield();
  release=true;
  writer.join(); successor.join();
  assert(outcome==runtime::SimulatedFenceSubmitV1::Applied);
  assert(next && next->term==2 && old_authority.snapshot()->effect_count==1);
  assert(old_adapter.commit(*old,report())==runtime::SimulatedFenceSubmitV1::Fenced);
  assert(new_adapter.commit(*next,report())==runtime::SimulatedFenceSubmitV1::Replay);
}

void writer_busy_then_recovered_successor() {
  TempDirectory temp;
  const auto wal=temp.path/"ingress.wal";
  const auto log=temp.path/"authority.log";
  runtime::SimulatedFenceSourceBindingV1 source;
  std::optional<runtime::SimulatedFenceTokenV1> next;
  {
    execution::ExecutionIngressJournal owner(wal,stream);
    source=binding(owner);
    runtime::SimulatedEpochFenceV1 authority(log,scope,
        runtime::SimulatedFenceOpenV1::CreateNew);
    ingress_fencing_sim::FencedIngressSimulationV1 first(authority,owner,source);
    const auto old=first.grant(11);
    assert(old);
    next=authority.grant(12); // term 2 is durable while old WAL lock remains held
    assert(next && next->term==2);
    assert(first.commit(*old,report())==runtime::SimulatedFenceSubmitV1::Fenced);
    assert(owner.last_durable_sequence()==0);
    execution::ExecutionIngressJournal busy(wal,stream,{},
        execution::IngressOpenMode::RecoverExisting,
        execution::IngressFileIdentityV1{source.wal_device,source.wal_inode});
    assert(!busy.healthy() &&
           busy.recovery_status()==execution::JournalRecoveryStatus::WriterBusy);
    ingress_fencing_sim::FencedIngressSimulationV1 successor(authority,busy,
                                                              source);
    assert(!successor.grant(13));
    assert(successor.commit(*next,report())==
           runtime::SimulatedFenceSubmitV1::Unavailable);
  }
  execution::ExecutionIngressJournal journal(wal,stream,{},
      execution::IngressOpenMode::RecoverExisting,
      execution::IngressFileIdentityV1{source.wal_device,source.wal_inode});
  runtime::SimulatedEpochFenceV1 authority(log,scope,
      runtime::SimulatedFenceOpenV1::RecoverExisting);
  ingress_fencing_sim::FencedIngressSimulationV1 successor(authority,journal,
                                                            source);
  assert(successor.commit(*next,report())==
         runtime::SimulatedFenceSubmitV1::Applied);
}

void torn_tail_recovers_but_complete_corruption_rejects() {
  TempDirectory temp;
  execution::ExecutionIngressJournal journal(temp.path/"ingress.wal",stream);
  const auto source=binding(journal);
  const auto log=temp.path/"authority.log";
  runtime::SimulatedEpochFenceV1 first(log,scope,
      runtime::SimulatedFenceOpenV1::CreateNew);
  ingress_fencing_sim::FencedIngressSimulationV1 adapter(first,journal,source);
  const auto old=adapter.grant(11);
  assert(old);
  const auto before=std::filesystem::file_size(log);
  int fd=::open(log.c_str(),O_WRONLY|O_APPEND|O_CLOEXEC);
  assert(fd>=0 && ::write(fd,"GFE1",4)==4 && ::fsync(fd)==0);
  ::close(fd);
  runtime::SimulatedEpochFenceV1 recovered(log,scope,
      runtime::SimulatedFenceOpenV1::RecoverExisting);
  assert(recovered.healthy() && std::filesystem::file_size(log)==before);
  ingress_fencing_sim::FencedIngressSimulationV1 retry(recovered,journal,source);
  const auto token=retry.grant(12);
  assert(token && token->term==2);
  assert(retry.commit(*token,report())==runtime::SimulatedFenceSubmitV1::Applied);
  fd=::open(log.c_str(),O_RDWR|O_CLOEXEC);
  assert(fd>=0);
  const char corrupt='X';
  assert(::pwrite(fd,&corrupt,1,static_cast<off_t>(before+16))==1);
  assert(::fsync(fd)==0);
  ::close(fd);
  runtime::SimulatedEpochFenceV1 invalid(log,scope,
      runtime::SimulatedFenceOpenV1::RecoverExisting);
  assert(!invalid.healthy());
  ingress_fencing_sim::FencedIngressSimulationV1 blocked(invalid,journal,source);
  assert(!blocked.grant(13));
}

void authority_path_replacement_fails_closed() {
  TempDirectory temp;
  execution::ExecutionIngressJournal journal(temp.path/"ingress.wal",stream);
  const auto log=temp.path/"authority.log";
  runtime::SimulatedEpochFenceV1 authority(log,scope,
      runtime::SimulatedFenceOpenV1::CreateNew);
  ingress_fencing_sim::FencedIngressSimulationV1 adapter(authority,journal,
                                                          binding(journal));
  const auto token=adapter.grant(11);
  assert(token);
  std::filesystem::rename(log,temp.path/"old-authority.log");
  std::filesystem::copy_file(temp.path/"old-authority.log",log);
  assert(adapter.commit(*token,report())==
         runtime::SimulatedFenceSubmitV1::Unavailable);
  assert(journal.last_durable_sequence()==0 && journal.ledger().size()==0);
}
} // namespace

int main() {
  one_report_replay_conflict_and_stale_owner();
  invalid_source_or_sequence_has_no_ingress_side_effect();
  wal_only_report_is_reconciled_without_second_fact();
  ingress_sync_failure_has_no_success_effect();
  uncertain_simulator_sync_reconciles_exact_report_after_restart();
  replaced_or_truncated_wal_cannot_replay_effect();
  callback_to_effect_replacement_has_no_ack_or_effect();
  successor_waits_for_callback_effect_order();
  writer_busy_then_recovered_successor();
  torn_tail_recovers_but_complete_corruption_rejects();
  authority_path_replacement_fails_closed();
}

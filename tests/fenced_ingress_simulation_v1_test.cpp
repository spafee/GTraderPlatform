#include <gtrader/ingress_fencing_sim/fenced_ingress_simulation_v1.hpp>

#include <cassert>
#include <cstdlib>
#include <filesystem>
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
    path=created;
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
} // namespace

int main() {
  one_report_replay_conflict_and_stale_owner();
  invalid_source_or_sequence_has_no_ingress_side_effect();
  wal_only_report_is_reconciled_without_second_fact();
}

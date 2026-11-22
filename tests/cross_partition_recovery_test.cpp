#include <gtrader/execution_flow/durable_pair_recovery.hpp>
#include <gtrader/positions/position_delta_projection.hpp>

#include <cassert>
#include <filesystem>
#include <functional>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {
void wait_success(pid_t child) {
  int status{};
  assert(::waitpid(child,&status,0)==child);
  assert(WIFEXITED(status) && WEXITSTATUS(status)==0);
}
}

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-cross-partition-XXXXXX";
  const char* created=::mkdtemp(pattern.data());
  assert(created);
  const auto dir=std::filesystem::path(created);
  const auto pairs_dir=dir/"pairs";
  std::filesystem::create_directory(pairs_dir);
  const auto oms_path=dir/"oms.wal";
  const auto buy_path=dir/"buy.wal";
  const auto sell_path=dir/"sell.wal";
  const execution::IngressStreamV1 buy_stream{1,90,7,42};
  const execution::IngressStreamV1 sell_stream{1,91,8,43};
  const contracts::ExecutionIntentV1 buy{101,1,10,501,7,99,
      contracts::Side::Buy,110,80,3101};
  const contracts::ExecutionIntentV1 sell{102,1,20,502,7,99,
      contracts::Side::Sell,90,60,3102};
  const crossing::PolicySnapshotV1 policy{5,{{1,10,20,7,99}}};
  const crossing::ReferencePriceV1 price{7,99,100,11,5};
  const runtime::EventEnvelopeV1 audit{90,1,99,45,1,5,6,1};
  const auto proposal=crossing::propose(buy,sell,policy,price,audit);
  assert(proposal.proposal);
  const execution_flow::AdmittedPairV1 admitted{
      *proposal.proposal,1001,1,1002,1,5001,5002};
  const execution::TradeReportV1 buy_report{
      {1,1,7,90,10,800,700,1},501,1001,1,10,4001,7,99,
      contracts::Side::Buy,30,100};
  const execution::TradeReportV1 sell_report{
      {2,1,8,91,20,800,700,1},502,1002,1,20,4002,7,99,
      contracts::Side::Sell,30,100};
  const execution_flow::PairBindingV1 original{
      admitted,runtime::identity_of(buy_report.envelope),
      runtime::identity_of(sell_report.envelope),2};
  const execution_flow::PairBindingV2 binding{original,42,43};
  const auto binding_path=execution_flow::pair_binding_path(pairs_dir,original);
  {
    oms::DurableReservationLedger oms(oms_path);
    assert(oms.healthy());
    assert(oms.add({1,1001,1,10,7,99,80,contracts::Side::Buy})==oms::Status::Ok);
    assert(oms.add({1,1002,1,20,7,99,60,contracts::Side::Sell})==oms::Status::Ok);
    assert(oms.reserve_pair(1,1,1001,1,1002,1,5001,5002,60)==oms::Status::Ok);
    execution_flow::DurablePairRecovery registration(binding_path,binding);
    assert(registration.healthy() && !registration.checkpointed());
  }
  const auto first=::fork();
  assert(first>=0);
  if (first==0) {
    execution::ExecutionIngressJournal ingress(buy_path,buy_stream);
    assert(ingress.append(buy_report).ack==execution::AckLevel::BusinessApplied);
    ::_exit(0);
  }
  wait_success(first);
  {
    execution::ExecutionIngressJournal buy_ingress(buy_path,buy_stream);
    execution::ExecutionIngressJournal sell_ingress(sell_path,sell_stream);
    oms::DurableReservationLedger oms(oms_path);
    execution_flow::DurablePairRecovery recovery(binding_path);
    assert(recovery.healthy() && recovery.scoped_binding());
    assert(recovery.scoped_binding()->buy_epoch==42);
    assert(recovery.reconcile(oms,buy_ingress,sell_ingress)==
           execution_flow::FlowStatus::NotCommitted);
    assert(oms.snapshot(1,1001)->executed==0);
  }
  const auto second=::fork();
  assert(second>=0);
  if (second==0) {
    execution::ExecutionIngressJournal ingress(sell_path,sell_stream);
    assert(ingress.append(sell_report).ack==execution::AckLevel::BusinessApplied);
    ::_exit(0);
  }
  wait_success(second);
  {
    execution::ExecutionIngressJournal buy_ingress(buy_path,buy_stream);
    execution::ExecutionIngressJournal sell_ingress(sell_path,sell_stream);
    oms::DurableReservationLedger oms(oms_path);
    std::vector<std::reference_wrapper<const execution::ExecutionIngressJournal>>
        missing{buy_ingress};
    const auto no_sell=execution_flow::reconcile_pair_directory(
        pairs_dir,oms,missing);
    assert(no_sell.scanned && no_sell.entries.size()==1);
    assert(no_sell.entries[0].flow_status==
           execution_flow::FlowStatus::SourceUnavailable);
    assert(oms.snapshot(1,1001)->executed==0);
    std::vector<std::reference_wrapper<const execution::ExecutionIngressJournal>>
        duplicate{buy_ingress,sell_ingress,sell_ingress};
    const auto ambiguous=execution_flow::reconcile_pair_directory(
        pairs_dir,oms,duplicate);
    assert(ambiguous.scanned && ambiguous.entries.size()==1);
    assert(ambiguous.entries[0].flow_status==
           execution_flow::FlowStatus::SourceUnavailable);
    execution::ExecutionIngressJournal wrong_epoch(
        dir/"wrong-epoch.wal",{1,91,8,44});
    execution_flow::DurablePairRecovery recovery(binding_path);
    assert(recovery.healthy());
    assert(recovery.reconcile(oms,buy_ingress,wrong_epoch)==
           execution_flow::FlowStatus::Mismatch);
    assert(oms.snapshot(1,1001)->executed==0);
  }
  for (int restart=0;restart<3;++restart) {
    execution::ExecutionIngressJournal buy_ingress(buy_path,buy_stream);
    execution::ExecutionIngressJournal sell_ingress(sell_path,sell_stream);
    oms::DurableReservationLedger oms(oms_path);
    std::vector<std::reference_wrapper<const execution::ExecutionIngressJournal>>
        sources{buy_ingress,sell_ingress};
    const auto scan=execution_flow::reconcile_pair_directory(
        pairs_dir,oms,sources);
    assert(scan.scanned && scan.entries.size()==1);
    assert(scan.entries[0].checkpointed);
    const auto projection=positions::PositionDeltaProjectionV1::rebuild(sources);
    assert(projection && projection->source_fact_count()==2);
    assert(projection->source_cursors().size()==2);
    assert(projection->source_cursors()[0].stream.partition_key==7);
    assert(projection->source_cursors()[0].last_classified_sequence==10);
    assert(projection->source_cursors()[0].fact_count==1);
    assert(projection->source_cursors()[1].stream.partition_key==8);
    assert(projection->source_cursors()[1].last_classified_sequence==20);
    assert(projection->source_cursors()[1].fact_count==1);
    assert(!projection->source_sequence().has_value());
    assert(projection->delta_lots(1,10,99)==30);
    assert(projection->delta_lots(1,20,99)==-30);
    if (restart==0)
      assert(scan.entries[0].flow_status==execution_flow::FlowStatus::Applied);
    assert(oms.snapshot(1,1001)->executed==30);
    assert(oms.snapshot(1,1002)->executed==30);
  }
  {
    execution::ExecutionIngressJournal buy_ingress(buy_path,buy_stream);
    execution::ExecutionIngressJournal sell_ingress(sell_path,sell_stream);
    std::vector<std::reference_wrapper<const execution::ExecutionIngressJournal>>
        sources{buy_ingress,sell_ingress};
    oms::DurableReservationLedger oms(oms_path);
    const auto consistent=execution_flow::reconcile_pair_directory(
        pairs_dir,oms,sources);
    assert(consistent.scanned && consistent.entries.size()==1);
    assert(consistent.entries[0].checkpointed);
    assert(consistent.entries[0].flow_status==execution_flow::FlowStatus::Replay);
    oms::DurableReservationLedger missing_oms(dir/"missing-oms.wal");
    const auto inconsistent=execution_flow::reconcile_pair_directory(
        pairs_dir,missing_oms,sources);
    assert(inconsistent.scanned && inconsistent.entries.size()==1);
    assert(inconsistent.entries[0].checkpointed);
    assert(inconsistent.entries[0].flow_status==
           execution_flow::FlowStatus::Mismatch);
    oms::DurableReservationLedger stale_oms(dir/"stale-oms.wal");
    assert(stale_oms.add({1,1001,1,10,7,99,80,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(stale_oms.add({1,1002,1,20,7,99,60,contracts::Side::Sell})==
           oms::Status::Ok);
    assert(stale_oms.reserve_pair(1,1,1001,1,1002,1,5001,5002,60)==
           oms::Status::Ok);
    const auto stale=execution_flow::reconcile_pair_directory(
        pairs_dir,stale_oms,sources);
    assert(stale.scanned && stale.entries.size()==1);
    assert(stale.entries[0].checkpointed);
    assert(stale.entries[0].flow_status==execution_flow::FlowStatus::Mismatch);
    assert(stale_oms.snapshot(1,1001)->executed==0);
    assert(stale_oms.snapshot(1,1002)->executed==0);
  }
  auto changed=binding;
  changed.sell_epoch=44;
  execution_flow::DurablePairRecovery mismatch(binding_path,changed);
  assert(!mismatch.healthy());
  assert(mismatch.recovery_status()==
         execution_flow::PairRecoveryStatus::BindingMismatch);
  std::filesystem::remove_all(dir);
}

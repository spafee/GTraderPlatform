#include <gtrader/execution_flow/confirmed_pair.hpp>
#include <gtrader/execution_flow/durable_pair_recovery.hpp>
#include <gtrader/positions/position_delta_projection.hpp>
#include <gtrader/execution_flow/source_registry.hpp>

#include <cassert>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
std::atomic<bool> fail_checkpoint_sync{false};
std::atomic<int> failed_syncs{0};
std::atomic<int> fail_sync_call{1};
dev_t checkpoint_device{};
ino_t checkpoint_inode{};

void wait_success(pid_t child) {
  int status{};
  assert(::waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
}

extern "C" int fsync(int descriptor) {
  struct stat info {};
  if (fail_checkpoint_sync.load() && ::fstat(descriptor, &info) == 0 &&
      info.st_dev == checkpoint_device && info.st_ino == checkpoint_inode) {
    if (++failed_syncs == fail_sync_call.load()) {
      errno = EIO;
      return -1;
    }
  }
  using Sync = int (*)(int);
  static const Sync real_sync = [] {
    const void* symbol = ::dlsym(RTLD_NEXT, "fsync");
    Sync result{};
    static_assert(sizeof(result) == sizeof(symbol));
    std::memcpy(&result, &symbol, sizeof(result));
    return result;
  }();
  return real_sync ? real_sync(descriptor) : -1;
}

int main() {
  using namespace gtrader;
  std::string pattern = "/tmp/gtrader-cross-journal-XXXXXX";
  const char* created = ::mkdtemp(pattern.data());
  assert(created != nullptr);
  const auto directory = std::filesystem::path(created);
  const auto oms_path = directory / "oms.wal";
  const auto ingress_path = directory / "ingress.wal";
  const auto binding_path = directory / "pair-binding.wal";
  const execution::IngressStreamV1 stream{1, 90, 7, 42};

  const contracts::ExecutionIntentV1 buy{101,1,10,501,7,99,
      contracts::Side::Buy,110,80,3101};
  const contracts::ExecutionIntentV1 sell{102,1,20,502,7,99,
      contracts::Side::Sell,90,60,3102};
  const crossing::PolicySnapshotV1 policy{5,{{1,10,20,7,99}}};
  const crossing::ReferencePriceV1 price{7,99,100,11,5};
  const runtime::EventEnvelopeV1 audit{90,1,99,45,1,5,6,1};
  const auto proposal = crossing::propose(buy,sell,policy,price,audit);
  assert(proposal.proposal && proposal.proposal->quantity_lots == 60);
  const execution_flow::AdmittedPairV1 admitted{
      *proposal.proposal,1001,1,1002,1,5001,5002};
  constexpr std::uint64_t rejected_external_command=6;
  constexpr std::uint64_t rejected_external_reservation=6001;
  constexpr std::uint64_t residual_external_command=7;
  constexpr std::uint64_t residual_external_reservation=6002;
  constexpr std::uint64_t external_residual_lots=20;
  const execution::TradeReportV1 buy_report{
      {1,1,7,90,10,800,700,1},501,1001,1,10,4001,7,99,
      contracts::Side::Buy,30,100};
  const execution::TradeReportV1 sell_report{
      {2,1,7,90,11,800,700,1},502,1002,1,20,4001,7,99,
      contracts::Side::Sell,30,100};
  const auto buy_event = runtime::identity_of(buy_report.envelope);
  const auto sell_event = runtime::identity_of(sell_report.envelope);
  const execution_flow::PairBindingV1 binding{
      admitted,buy_event,sell_event,2};

  {
    const auto absent_path = directory / "absent.gtb";
    execution_flow::DurablePairRecovery absent(
        absent_path,std::nullopt,
        execution_flow::PairOpenMode::RecoverExisting);
    assert(!absent.healthy() && !std::filesystem::exists(absent_path));
  }

  {
    struct stat info {};
    assert(::stat(directory.c_str(), &info) == 0);
    checkpoint_device = info.st_dev;
    checkpoint_inode = info.st_ino;
    failed_syncs = 0;
    fail_sync_call = 2;
    fail_checkpoint_sync = true;
    execution_flow::DurablePairRecovery uncertain(
        directory / "unconfirmed-binding.wal",binding);
    fail_checkpoint_sync = false;
    assert(!uncertain.healthy() && failed_syncs == 2);
    fail_sync_call = 1;
  }

  {
    const auto path=directory/"uncertain-registration.gtb";
    assert(std::ofstream(path));
    struct stat info {};
    assert(::stat(path.c_str(),&info)==0);
    checkpoint_device=info.st_dev;
    checkpoint_inode=info.st_ino;
    failed_syncs=0;
    fail_checkpoint_sync=true;
    execution_flow::DurablePairRecovery registration(path,binding);
    assert(!registration.healthy() && failed_syncs==1 &&
           registration.recovery_status()==execution_flow::PairRecoveryStatus::IoError);
    const auto binding_bytes=std::filesystem::file_size(path);
    assert(binding_bytes>0);

    failed_syncs=0;
    execution_flow::DurablePairRecovery uncertain(
        path,std::nullopt,execution_flow::PairOpenMode::RecoverExisting);
    fail_checkpoint_sync=false;
    assert(!uncertain.healthy() && !uncertain.checkpointed() && failed_syncs==1 &&
           uncertain.recovery_status()==execution_flow::PairRecoveryStatus::IoError &&
           std::filesystem::file_size(path)==binding_bytes);

    execution_flow::DurablePairRecovery confirmed(
        path,binding,execution_flow::PairOpenMode::RecoverExisting);
    assert(confirmed.healthy() && !confirmed.checkpointed() &&
           std::filesystem::file_size(path)==binding_bytes);
  }

  {
    oms::DurableReservationLedger oms(oms_path);
    assert(oms.healthy());
    assert(oms.add({1,1001,1,10,7,99,80,contracts::Side::Buy}) == oms::Status::Ok);
    assert(oms.add({1,1002,1,20,7,99,60,contracts::Side::Sell}) == oms::Status::Ok);
    assert(oms.reserve_pair(1,1,1001,1,1002,1,5001,5002,
                            admitted.proposal.quantity_lots) == oms::Status::Ok);
    assert(oms.reserve_external(rejected_external_command,1,1001,1,
        rejected_external_reservation,external_residual_lots+1) == oms::Status::NoCapacity);
    assert(!oms.snapshot_hold(1,rejected_external_reservation));
    execution_flow::DurablePairRecovery registration(binding_path,binding);
    assert(registration.healthy() && !registration.checkpointed());
  }

  const auto ingress_child = ::fork();
  assert(ingress_child >= 0);
  if (ingress_child == 0) {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    assert(ingress.healthy());
    assert(ingress.append(buy_report).ack == execution::AckLevel::BusinessApplied);
    ::_exit(0); // first fact committed; pair still incomplete
  }
  wait_success(ingress_child);
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(oms_path);
    execution_flow::DurablePairRecovery recovery(binding_path);
    assert(ingress.healthy() && ingress.ledger().size() == 1);
    assert(recovery.healthy() && !recovery.checkpointed());
    assert(recovery.reconcile(oms,ingress) ==
           execution_flow::FlowStatus::NotCommitted);
    const auto buy_state=oms.snapshot(1,1001);
    const auto sell_state=oms.snapshot(1,1002);
    assert(buy_state && sell_state &&
           buy_state->executed==0 && sell_state->executed==0 &&
           buy_state->internal==60 && sell_state->internal==60 &&
           buy_state->available()==external_residual_lots &&
           !oms.snapshot_hold(1,rejected_external_reservation));
    assert(oms.reserve_external(rejected_external_command,1,1001,1,
        rejected_external_reservation,external_residual_lots+1) == oms::Status::NoCapacity);
    assert(oms.reserve_external(rejected_external_command,1,1001,1,
        rejected_external_reservation,external_residual_lots) == oms::Status::IdempotencyConflict);
  }
  const auto second_ingress_child = ::fork();
  assert(second_ingress_child >= 0);
  if (second_ingress_child == 0) {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    assert(ingress.healthy() && ingress.ledger().size() == 1);
    assert(ingress.append(sell_report).ack == execution::AckLevel::BusinessApplied);
    ::_exit(0); // both facts committed; OMS has not consumed either
  }
  wait_success(second_ingress_child);
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(oms_path);
    assert(ingress.healthy() && ingress.ledger().size() == 2);
    assert(oms.healthy() && oms.snapshot(1,1001)->internal == 60);
    assert(oms.snapshot(1,1001)->executed == 0);
    const auto pending_positions =
        positions::PositionDeltaProjectionV1::rebuild(ingress);
    assert(pending_positions && pending_positions->source_fact_count() == 2);
    assert(pending_positions->delta_lots(1,10,99) == 30);
    assert(pending_positions->delta_lots(1,20,99) == -30);
    execution_flow::DurablePairRecovery registration(binding_path);
    assert(registration.healthy() && !registration.checkpointed());
    assert(registration.binding().admitted.buy_reservation_id == 5001);
  }

  const auto uncertain_oms_path=directory/"oms-uncertain.wal";
  std::filesystem::copy_file(oms_path,uncertain_oms_path);
  const auto pre_fill_size=std::filesystem::file_size(uncertain_oms_path);
  const auto failed_oms_child=::fork();
  assert(failed_oms_child>=0);
  if (failed_oms_child==0) {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(uncertain_oms_path);
    assert(ingress.healthy() && oms.healthy());
    struct stat info {};
    assert(::stat(uncertain_oms_path.c_str(),&info)==0);
    checkpoint_device=info.st_dev;
    checkpoint_inode=info.st_ino;
    failed_syncs=0;
    fail_checkpoint_sync=true;
    assert(execution_flow::apply_confirmed_pair(oms,ingress,admitted,
        buy_event,sell_event,2)==execution_flow::FlowStatus::OmsRejected);
    fail_checkpoint_sync=false;
    assert(failed_syncs==1 && !oms.healthy());
    ::_exit(0); // OMS frame written, fsync failed, ACK uncertain
  }
  wait_success(failed_oms_child);
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(uncertain_oms_path);
    assert(oms.healthy() && oms.snapshot(1,1001)->executed==30);
    assert(execution_flow::apply_confirmed_pair(oms,ingress,admitted,
        buy_event,sell_event,2)==execution_flow::FlowStatus::Replay);
  }
  std::filesystem::resize_file(uncertain_oms_path,pre_fill_size);
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(uncertain_oms_path);
    assert(oms.healthy() && oms.snapshot(1,1001)->executed==0);
    assert(execution_flow::apply_confirmed_pair(oms,ingress,admitted,
        buy_event,sell_event,2)==execution_flow::FlowStatus::Applied);
    assert(oms.snapshot(1,1001)->executed==30);
  }

  const auto oms_child = ::fork();
  assert(oms_child >= 0);
  if (oms_child == 0) {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(oms_path);
    assert(execution_flow::apply_confirmed_pair(oms,ingress,admitted,
        buy_event,sell_event,2) == execution_flow::FlowStatus::Applied);
    ::_exit(0); // OMS command fsynced; caller never sees its result
  }
  wait_success(oms_child);
  const auto binding_size = std::filesystem::file_size(binding_path);
  const auto failed_checkpoint_child = ::fork();
  assert(failed_checkpoint_child >= 0);
  if (failed_checkpoint_child == 0) {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(oms_path);
    execution_flow::DurablePairRecovery recovery(binding_path);
    assert(recovery.healthy() && !recovery.checkpointed());
    struct stat info {};
    assert(::stat(binding_path.c_str(), &info) == 0);
    checkpoint_device = info.st_dev;
    checkpoint_inode = info.st_ino;
    failed_syncs = 0;
    fail_checkpoint_sync = true;
    assert(recovery.reconcile(oms,ingress) ==
           execution_flow::FlowStatus::CheckpointIoError);
    fail_checkpoint_sync = false;
    assert(failed_syncs == 1 && !recovery.healthy());
    ::_exit(0); // OMS was durable; checkpoint ACK was uncertain
  }
  wait_success(failed_checkpoint_child);
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(oms_path);
    struct stat info {};
    assert(::stat(binding_path.c_str(),&info)==0);
    checkpoint_device=info.st_dev;
    checkpoint_inode=info.st_ino;
    assert(std::filesystem::file_size(binding_path)==2*binding_size);
    failed_syncs=0;
    fail_sync_call=1;
    fail_checkpoint_sync=true;
    execution_flow::DurablePairRecovery uncertain(
        binding_path,std::nullopt,execution_flow::PairOpenMode::RecoverExisting);
    const auto result=uncertain.reconcile(oms,ingress);
    fail_checkpoint_sync=false;
    assert(result==execution_flow::FlowStatus::CheckpointIoError &&
           !uncertain.healthy() && !uncertain.checkpointed() && failed_syncs==1);
    assert(uncertain.recovery_status()==execution_flow::PairRecoveryStatus::IoError &&
           oms.snapshot(1,1001)->executed==30 &&
           std::filesystem::file_size(binding_path)==2*binding_size);
  }
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(oms_path);
    execution_flow::DurablePairRecovery survived(binding_path);
    assert(survived.healthy() && survived.checkpointed());
    assert(survived.reconcile(oms,ingress) ==
           execution_flow::FlowStatus::Replay);
    assert(oms.snapshot(1,1001)->executed == 30);
  }
  std::filesystem::resize_file(binding_path,binding_size);
  {
    std::ofstream torn(binding_path, std::ios::binary | std::ios::app);
    torn.write("GTC", 3);
  }
  const auto checkpoint_child = ::fork();
  assert(checkpoint_child >= 0);
  if (checkpoint_child == 0) {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(oms_path);
    execution_flow::DurablePairRecovery recovery(binding_path);
    assert(recovery.healthy() && !recovery.checkpointed());
    assert(std::filesystem::file_size(binding_path) == binding_size);
    assert(recovery.reconcile(oms,ingress) == execution_flow::FlowStatus::Replay);
    assert(recovery.checkpointed());
    ::_exit(0); // checkpoint fsynced; no destructor
  }
  wait_success(checkpoint_child);
  for (int restart = 0; restart < 3; ++restart) {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    oms::DurableReservationLedger oms(oms_path);
    assert(ingress.healthy() && oms.healthy());
    execution_flow::DurablePairRecovery recovery(binding_path);
    assert(recovery.healthy() && recovery.checkpointed());
    assert(recovery.reconcile(oms,ingress) == execution_flow::FlowStatus::Replay);
    assert(recovery.checkpointed());
    assert(oms.reserve_external(residual_external_command,1,1001,1,
        residual_external_reservation,external_residual_lots) ==
        (restart==0 ? oms::Status::Ok : oms::Status::Replay));
    assert(oms.reserve_external(rejected_external_command,1,1001,1,
        rejected_external_reservation,external_residual_lots+1)==
        oms::Status::NoCapacity);
    assert(oms.reserve_external(rejected_external_command,1,1001,1,
        rejected_external_reservation,external_residual_lots)==
        oms::Status::IdempotencyConflict);
    const auto buy_state = oms.snapshot(1,1001);
    const auto sell_state = oms.snapshot(1,1002);
    assert(buy_state && sell_state &&
           buy_state->executed==30 && buy_state->internal==30 &&
           buy_state->external==external_residual_lots && buy_state->available()==0 &&
           sell_state->executed==30 && sell_state->internal==30 &&
           sell_state->external==0 && sell_state->available()==0);
    assert(!oms.snapshot_hold(1,rejected_external_reservation));
    const auto positions = positions::PositionDeltaProjectionV1::rebuild(ingress);
    assert(positions.has_value());
    assert(positions->source_fact_count() == 2);
    assert(positions->delta_lots(1,10,99) == 30);
    assert(positions->delta_lots(1,20,99) == -30);
  }
  const auto pairs_directory = directory / "pairs";
  const auto registry_path = directory / "sources.gts";
  std::filesystem::create_directory(pairs_directory);
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(ingress.healthy() && registry.healthy());
    assert(registry.register_source(ingress));
  }
  auto later = binding;
  later.command_id = 3;
  later.buy_event.event_id = 99;
  later.sell_event.event_id = 100;
  {
    execution_flow::DurablePairRecovery first(
        execution_flow::pair_binding_path(pairs_directory,binding),binding);
    execution_flow::DurablePairRecovery second(
        execution_flow::pair_binding_path(pairs_directory,later),later);
    assert(first.healthy() && second.healthy());
  }
  {
    oms::DurableReservationLedger oms(oms_path);
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto scan = execution_flow::reconcile_registered_pair_directory(
        pairs_directory,oms,registry);
    assert(scan.scanned && scan.entries.size() == 2);
    assert(scan.entries[0].flow_status == execution_flow::FlowStatus::Replay);
    assert(scan.entries[0].checkpointed);
    assert(scan.entries[1].flow_status ==
           execution_flow::FlowStatus::NotCommitted);
    assert(!scan.entries[1].checkpointed);
  }
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    auto second_buy=buy_report;
    second_buy.envelope.event_id=99;
    second_buy.envelope.producer_sequence=12;
    second_buy.execution_id=503;
    second_buy.quantity_lots=10;
    auto second_sell=sell_report;
    second_sell.envelope.event_id=100;
    second_sell.envelope.producer_sequence=13;
    second_sell.execution_id=504;
    second_sell.quantity_lots=10;
    assert(ingress.append(second_buy).ack==
           execution::AckLevel::BusinessApplied);
    assert(ingress.append(second_sell).ack==
           execution::AckLevel::BusinessApplied);
  }
  {
    std::ofstream corrupt(execution_flow::pair_binding_path(
        pairs_directory,1,4),std::ios::binary);
    corrupt.write("bad",3);
  }
  {
    oms::DurableReservationLedger oms(oms_path);
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto scan = execution_flow::reconcile_registered_pair_directory(
        pairs_directory,oms,registry);
    assert(scan.scanned && scan.entries.size() == 3);
    assert(scan.entries[0].checkpointed);
    assert(scan.entries[1].flow_status ==
           execution_flow::FlowStatus::Applied);
    assert(scan.entries[1].checkpointed);
    assert(oms.snapshot(1,1001)->executed==40);
    assert(oms.snapshot(1,1002)->executed==40);
    const auto projection=positions::PositionDeltaProjectionV1::rebuild(registry);
    assert(projection && projection->source_fact_count()==4);
    assert(projection->delta_lots(1,10,99)==40);
    assert(projection->delta_lots(1,20,99)==-40);
    assert(scan.entries[2].recovery_status ==
           execution_flow::PairRecoveryStatus::CorruptJournal);
    assert(!scan.entries[2].flow_status.has_value());
  }
  {
    oms::DurableReservationLedger oms(oms_path);
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto scan=execution_flow::reconcile_registered_pair_directory(
        pairs_directory,oms,registry);
    assert(scan.scanned && scan.entries.size()==3);
    assert(scan.entries[0].flow_status==execution_flow::FlowStatus::Replay);
    assert(scan.entries[1].flow_status==execution_flow::FlowStatus::Replay);
    assert(oms.snapshot(1,1001)->executed==40);
    assert(oms.snapshot(1,1002)->executed==40);
    const auto projection=positions::PositionDeltaProjectionV1::rebuild(registry);
    assert(projection && projection->source_fact_count()==4);
    assert(projection->delta_lots(1,10,99)==40);
    assert(projection->delta_lots(1,20,99)==-40);
  }
  {
    using namespace execution;
    using namespace execution_flow;
    auto next_pair=binding;
    next_pair.command_id=5;
    next_pair.buy_event.event_id=101;
    next_pair.sell_event.event_id=102;
    const auto next_path=pair_binding_path(pairs_directory,next_pair);
    auto next_buy=buy_report;
    next_buy.envelope.event_id=101;
    next_buy.envelope.producer_sequence=14;
    next_buy.execution_id=505;
    next_buy.quantity_lots=5;
    auto next_sell=sell_report;
    next_sell.envelope.event_id=102;
    next_sell.envelope.producer_sequence=15;
    next_sell.execution_id=506;
    next_sell.quantity_lots=5;
    auto admitted=next_buy;
    admitted.envelope.event_id=103;
    admitted.envelope.producer_sequence=16;
    admitted.execution_id=507;
    auto reconciled=admitted;
    reconciled.envelope.event_id=104;
    reconciled.envelope.producer_sequence=17;
    reconciled.execution_id=508;
    bool admission_active=true;
    bool revoke_admission_after_open=false;
    const auto admit=[&](const TradeReportV1& report) {
      if (report.execution_id==admitted.execution_id) return admission_active;
      return report.execution_id>=501 &&
          report.execution_id<admitted.execution_id;
    };
    int witness_checks=0;
    bool revoke_after_open=false;
    const auto verify=[&](const TradeReportV1& report,
                          const IngressReconciliationWitnessV1& witness) {
      ++witness_checks;
      if (revoke_admission_after_open && witness_checks==2)
        admission_active=false;
      return (!revoke_after_open || witness_checks==1) &&
          report.execution_id==reconciled.execution_id &&
          witness.authority_bytes==std::vector<std::uint8_t>{1};
    };

    {
      ExecutionIngressJournal ingress(ingress_path,stream);
      assert(ingress.healthy());
      assert(ingress.append(next_buy).ack==AckLevel::BusinessApplied);
      assert(ingress.append(next_sell).ack==AckLevel::BusinessApplied);
    }
    {
      ExecutionIngressJournal ingress(ingress_path,stream,{},
          IngressOpenMode::RecoverExisting,{},admit,verify);
      assert(ingress.healthy());
      assert(ingress.commit_raw_trade(admitted).status==IngressAppendStatus::RawDurable);
      assert(ingress.classify_raw_trade().ack==AckLevel::BusinessApplied);
      assert(ingress.commit_raw_trade(reconciled).status==IngressAppendStatus::RawDurable);
    }
    {
      ExecutionIngressJournal pending(ingress_path,stream,{},
          IngressOpenMode::RecoverExisting,{},admit,verify);
      const auto cut=pending.validated_unclassified_raw_cut();
      assert(cut);
      assert(pending.reconcile_unclassified_raw({1,*cut,{1}}).status==
             IngressAppendStatus::ReconciliationCommitted);
    }
    {
      DurablePairRecovery next(next_path,next_pair);
      assert(next.healthy() && !next.checkpointed());
    }
    const auto bytes=[](const std::filesystem::path& path) {
      std::ifstream input(path,std::ios::binary);
      assert(input);
      return std::string(std::istreambuf_iterator<char>(input),{});
    };
    const auto initial_oms=bytes(oms_path);
    const auto initial_pair=bytes(next_path);
    const auto initial_ingress=bytes(ingress_path);
    oms::DurableReservationLedger oms(oms_path);
    DurableIngressSourceRegistry registry(registry_path,
        SourceRegistryOpenMode::RecoverExisting);
    assert(!reconcile_registered_pair_directory(pairs_directory,oms,registry).scanned);
    assert(!reconcile_registered_pair_directory(pairs_directory,oms,registry,verify).scanned);
    assert(!reconcile_registered_pair_directory(pairs_directory,oms,registry,{},admit).scanned);
    witness_checks=0;
    revoke_after_open=true;
    assert(!reconcile_registered_pair_directory(
        pairs_directory,oms,registry,verify,admit).scanned);
    assert(witness_checks>=2);
    assert(bytes(oms_path)==initial_oms && bytes(next_path)==initial_pair &&
           bytes(ingress_path)==initial_ingress);

    revoke_after_open=false;
    witness_checks=0;
    revoke_admission_after_open=true;
    assert(!reconcile_registered_pair_directory(
        pairs_directory,oms,registry,verify,admit).scanned);
    assert(!admission_active && bytes(oms_path)==initial_oms &&
           bytes(next_path)==initial_pair && bytes(ingress_path)==initial_ingress);
    revoke_admission_after_open=false;
    admission_active=true;

    const auto earlier_path=directory/"earlier.gtw";
    DurableIngressSourceRegistry ordered_registry(directory/"ordered.gts");
    {
      ExecutionIngressJournal earlier(earlier_path,{1,91,7,43});
      assert(earlier.healthy() && ordered_registry.register_source(earlier));
      ExecutionIngressJournal ingress(ingress_path,stream,{},
          IngressOpenMode::RecoverExisting,{},admit,verify);
      assert(ingress.healthy() && ordered_registry.register_source(ingress));
    }
    const auto earlier_bytes=bytes(earlier_path);
    witness_checks=0;
    const auto change_earlier=[&](const TradeReportV1& report,
                               const IngressReconciliationWitnessV1& witness) {
      if (!verify(report,witness)) return false;
      if (witness_checks==2) {
        std::ofstream output(earlier_path,std::ios::binary|std::ios::app);
        output.put('x');
        assert(output);
      }
      return true;
    };
    assert(!reconcile_registered_pair_directory(
        pairs_directory,oms,ordered_registry,change_earlier,admit).scanned);
    assert(bytes(earlier_path)==earlier_bytes+"x");
    assert(bytes(oms_path)==initial_oms && bytes(next_path)==initial_pair &&
           bytes(ingress_path)==initial_ingress);
    std::filesystem::resize_file(earlier_path,earlier_bytes.size());

    const auto scan=reconcile_registered_pair_directory(
        pairs_directory,oms,registry,verify,admit);
    assert(scan.scanned && scan.entries.size()==4);
    assert(scan.entries.back().path==next_path &&
           scan.entries.back().flow_status==FlowStatus::Applied &&
           scan.entries.back().checkpointed);
    assert(oms.snapshot(1,1001)->executed==45 &&
           oms.snapshot(1,1002)->executed==45);
    const auto updated_oms=bytes(oms_path);
    const auto updated_pair=bytes(next_path);
    const auto replay=reconcile_registered_pair_directory(
        pairs_directory,oms,registry,verify,admit);
    assert(replay.scanned && replay.entries.back().flow_status==FlowStatus::Replay);
    assert(bytes(oms_path)==updated_oms && bytes(next_path)==updated_pair &&
           bytes(ingress_path)==initial_ingress);
  }
  auto changed = binding;
  changed.admitted.buy_reservation_id = 9999;
  execution_flow::DurablePairRecovery conflicting(binding_path,changed);
  assert(!conflicting.healthy());
  assert(conflicting.recovery_status() ==
         execution_flow::PairRecoveryStatus::BindingMismatch);
  {
    std::fstream corrupt(binding_path,
        std::ios::binary | std::ios::in | std::ios::out);
    corrupt.seekp(30);
    corrupt.put('x');
  }
  execution_flow::DurablePairRecovery rejected(binding_path);
  assert(!rejected.healthy());
  assert(rejected.recovery_status() ==
         execution_flow::PairRecoveryStatus::CorruptJournal);
  std::filesystem::remove_all(directory);
}

#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>
#include <gtrader/positions/position_delta_projection_v2.hpp>

#include <cassert>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {
std::atomic<bool> fail_checkpoint_sync{false};
dev_t checkpoint_device{};
ino_t checkpoint_inode{};
}
extern "C" int fsync(int descriptor) {
  struct stat info{};
  if (fail_checkpoint_sync.load() && ::fstat(descriptor,&info)==0 &&
      info.st_dev==checkpoint_device && info.st_ino==checkpoint_inode) {
    fail_checkpoint_sync=false;
    errno=EIO;
    return -1;
  }
  using Sync=int (*)(int);
  static const Sync real_sync=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"fsync");
    Sync result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  return real_sync ? real_sync(descriptor) : -1;
}

int main() {
  using namespace gtrader;
  using namespace execution;
  using namespace execution_flow;
  const auto directory=std::filesystem::temp_directory_path()/
      ("gtrader-correction-recovery-"+std::to_string(::getpid()));
  std::filesystem::create_directories(directory);
  const auto ingress_path=directory/"original.gtw";
  const auto correction_path=directory/"correction.gtc";
  const auto oms_path=directory/"orders.omj";
  const auto binding_path=directory/"reverse.gtr";
  const ExecutionTargetKeyV2 target{1,7,4001,500};
  const SourceEventKeyV2 original_source{1,90,7,42,700};
  const SourceEventKeyV2 correction_source{1,90,7,42,701};
  const CorrectionBindingV2 binding{
      target,original_source,correction_source,900,93};
  ExecutionCorrectionV2 reverse{
      701,1,7,90,42,11,900,700,target,0,1,CorrectionKindV2::Reverse};
  reverse.source_key=correction_source;
  reverse.target_source_key=original_source;

  {
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(correction_path);
    oms::DurableReservationLedger oms(oms_path);
    DurableCorrectionRecoveryV2 recovery(binding_path,binding);
    assert(recovery.healthy() && !recovery.checkpointed());
    const auto correction_empty=corrections.journal_position();
    const auto recovery_initial=recovery.journal_position();
    assert(correction_empty && (*correction_empty)[2]==0);
    assert(recovery_initial && (*recovery_initial)[2]>0);
    const TradeReportV1 original{
        {700,1,7,90,10,800,700,1},500,901,1,10,4001,7,99,
        contracts::Side::Buy,4,100};
    assert(ingress.append(original).ack==AckLevel::BusinessApplied);
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
    assert(oms.reserve_external(91,1,901,1,801,4)==oms::Status::Ok);
    assert(oms.apply_external_fill_v2(92,1,7,4001,801,500,4)==
           oms::Status::Ok);
    assert(recovery.reconcile(ingress,corrections,oms)==
           CorrectionFlowStatusV2::Pending);
    assert(oms.snapshot(1,901)->executed==4);
    assert(ingress.commit_raw_correction(reverse).ack==
           AckLevel::DurableCommitted);
    assert(corrections.commit(reverse)==CorrectionStatusV2::DurableCommitted);
    assert(recovery.reconcile(ingress,corrections,oms)==
           CorrectionFlowStatusV2::Applied);
    assert(recovery.checkpointed());
    const auto correction_cut=corrections.journal_position();
    const auto recovery_cut=recovery.journal_position();
    assert(correction_cut && (*correction_cut)[2]>(*correction_empty)[2]);
    assert(recovery_cut && (*recovery_cut)[0]==(*recovery_initial)[0] &&
           (*recovery_cut)[1]==(*recovery_initial)[1] &&
           (*recovery_cut)[2]>(*recovery_initial)[2]);
    const auto moved_correction=directory/"moved-correction.gtc";
    std::filesystem::rename(correction_path,moved_correction);
    std::filesystem::copy_file(moved_correction,correction_path);
    assert(!corrections.journal_position());
    std::filesystem::remove(correction_path);
    std::filesystem::rename(moved_correction,correction_path);
    const auto moved_recovery=directory/"moved-reverse.gtr";
    std::filesystem::rename(binding_path,moved_recovery);
    std::filesystem::copy_file(moved_recovery,binding_path);
    assert(!recovery.journal_position());
    std::filesystem::remove(binding_path);
    std::filesystem::rename(moved_recovery,binding_path);
    assert(oms.snapshot(1,901)->executed==0);
  }
  const auto competing_raw_path=directory/"competing-raw.gtw";
  std::filesystem::copy_file(ingress_path,competing_raw_path);
  {
    ExecutionIngressJournal competing(competing_raw_path,{1,90,7,42});
    auto fork=reverse;
    fork.source_event_id=702;
    fork.source_key.event_id=702;
    fork.producer_sequence=12;
    assert(competing.commit_raw_correction(fork).ack==
           AckLevel::DurableCommitted);
    DurableCorrectionJournalV2 corrections(correction_path);
    oms::DurableReservationLedger oms(oms_path);
    DurableCorrectionRecoveryV2 recovery(binding_path);
    assert(recovery.reconcile(competing,corrections,oms)==
           CorrectionFlowStatusV2::Mismatch);
  }
  {
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(correction_path);
    oms::DurableReservationLedger oms(oms_path);
    DurableCorrectionRecoveryV2 recovery(binding_path);
    assert(recovery.healthy() && recovery.checkpointed());
    assert(recovery.reconcile(ingress,corrections,oms)==
           CorrectionFlowStatusV2::Replay);
    assert(oms.snapshot(1,901)->executed==0);
  }
  {
    const auto stale_path=directory/"stale-reconcile.gtw";
    std::filesystem::copy_file(ingress_path,stale_path);
    ExecutionIngressJournal ingress(stale_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(correction_path);
    oms::DurableReservationLedger oms(oms_path);
    DurableCorrectionRecoveryV2 recovery(binding_path);
    std::filesystem::rename(stale_path,directory/"detached-reconcile.gtw");
    { std::ofstream replacement(stale_path); }
    assert(recovery.reconcile(ingress,corrections,oms)==
           CorrectionFlowStatusV2::Mismatch);
  }
  {
    const auto stale_path=directory/"stale-reconcile.gtc";
    std::filesystem::copy_file(correction_path,stale_path);
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(stale_path);
    oms::DurableReservationLedger oms(oms_path);
    DurableCorrectionRecoveryV2 recovery(binding_path);
    std::filesystem::rename(stale_path,directory/"detached-reconcile.gtc");
    { std::ofstream replacement(stale_path); }
    assert(recovery.reconcile(ingress,corrections,oms)==
           CorrectionFlowStatusV2::Mismatch);
  }
  {
    const auto stale_path=directory/"stale-reconcile.omj";
    std::filesystem::copy_file(oms_path,stale_path);
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(correction_path);
    oms::DurableReservationLedger oms(stale_path);
    DurableCorrectionRecoveryV2 recovery(binding_path);
    std::filesystem::rename(stale_path,directory/"detached-reconcile.omj");
    { std::ofstream replacement(stale_path); }
    assert(recovery.reconcile(ingress,corrections,oms)==
           CorrectionFlowStatusV2::Mismatch);
  }
  {
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(correction_path);
    oms::DurableReservationLedger empty_oms(directory/"empty.omj");
    DurableCorrectionRecoveryV2 recovery(binding_path);
    assert(recovery.reconcile(ingress,corrections,empty_oms)==
           CorrectionFlowStatusV2::Mismatch);
    assert(recovery.checkpointed());
  }
  {
    ExecutionIngressJournal missing(directory/"missing.gtw",{1,90,7,42});
    DurableCorrectionJournalV2 corrections(correction_path);
    oms::DurableReservationLedger oms(oms_path);
    DurableCorrectionRecoveryV2 recovery(binding_path);
    assert(recovery.reconcile(missing,corrections,oms)==
           CorrectionFlowStatusV2::Mismatch);
    assert(recovery.checkpointed());
  }
  {
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 missing_target(directory/"missing-target.gtc");
    auto unrelated=reverse;
    unrelated.target.execution_id=999;
    unrelated.correction_id=901;
    unrelated.source_event_id=702;
    unrelated.source_key.event_id=702;
    assert(missing_target.commit(unrelated)==
           CorrectionStatusV2::DurableCommitted);
    oms::DurableReservationLedger oms(oms_path);
    DurableCorrectionRecoveryV2 recovery(binding_path);
    assert(recovery.reconcile(ingress,missing_target,oms)==
           CorrectionFlowStatusV2::Mismatch);
    assert(recovery.checkpointed());
  }
  {
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 altered(directory/"altered.gtc");
    auto changed=reverse;
    changed.producer_sequence=12;
    assert(altered.commit(changed)==CorrectionStatusV2::DurableCommitted);
    oms::DurableReservationLedger oms(oms_path);
    DurableCorrectionRecoveryV2 recovery(binding_path);
    assert(recovery.reconcile(ingress,altered,oms)==
           CorrectionFlowStatusV2::Mismatch);
  }
  std::filesystem::resize_file(binding_path,
                               std::filesystem::file_size(binding_path)-4);
  {
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(correction_path);
    oms::DurableReservationLedger oms(oms_path);
    DurableCorrectionRecoveryV2 recovery(binding_path);
    assert(recovery.healthy() && !recovery.checkpointed());
    struct stat info{};
    assert(::stat(binding_path.c_str(),&info)==0);
    checkpoint_device=info.st_dev;
    checkpoint_inode=info.st_ino;
    fail_checkpoint_sync=true;
    assert(recovery.reconcile(ingress,corrections,oms)==
           CorrectionFlowStatusV2::CheckpointIoError);
    assert(!recovery.healthy());
    assert(!fail_checkpoint_sync.load());
    assert(oms.snapshot(1,901)->executed==0);
  }
  {
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(correction_path);
    oms::DurableReservationLedger oms(oms_path);
    DurableCorrectionRecoveryV2 recovery(binding_path);
    assert(recovery.healthy() && recovery.checkpointed());
    assert(recovery.reconcile(ingress,corrections,oms)==
           CorrectionFlowStatusV2::Replay);
    assert(oms.snapshot(1,901)->executed==0);
  }
  std::filesystem::resize_file(binding_path,
                               std::filesystem::file_size(binding_path)-4);
  {
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(correction_path);
    oms::DurableReservationLedger oms(oms_path);
    DurableCorrectionRecoveryV2 recovery(binding_path);
    assert(recovery.healthy() && !recovery.checkpointed());
    assert(recovery.reconcile(ingress,corrections,oms)==
           CorrectionFlowStatusV2::Replay);
    assert(recovery.checkpointed());
    assert(oms.snapshot(1,901)->executed==0);
  }
  const auto corrupt_path=directory/"corrupt.gtr";
  std::filesystem::copy_file(binding_path,corrupt_path);
  {
    std::fstream corrupt(corrupt_path,std::ios::in|std::ios::out|
                                    std::ios::binary);
    corrupt.seekp(30);
    corrupt.put('x');
  }
  {
    DurableCorrectionRecoveryV2 corrupt(corrupt_path);
    assert(!corrupt.healthy());
    assert(corrupt.recovery_status()==
           CorrectionRecoveryStatusV2::CorruptJournal);
  }
  {
    auto wrong_binding=binding;
    wrong_binding.correction_id=901;
    wrong_binding.oms_command_id=94;
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(correction_path);
    oms::DurableReservationLedger oms(oms_path);
    DurableCorrectionRecoveryV2 recovery(directory/"wrong.gtr",wrong_binding);
    assert(recovery.healthy());
    assert(recovery.reconcile(ingress,corrections,oms)==
           CorrectionFlowStatusV2::Mismatch);
    assert(!recovery.checkpointed());
  }
  {
    auto wrong_binding=binding;
    wrong_binding.original_source.event_id=702;
    wrong_binding.oms_command_id=95;
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(correction_path);
    oms::DurableReservationLedger oms(oms_path);
    DurableCorrectionRecoveryV2 recovery(directory/"wrong-original.gtr",
                                         wrong_binding);
    assert(recovery.healthy());
    assert(recovery.reconcile(ingress,corrections,oms)==
           CorrectionFlowStatusV2::Mismatch);
    assert(!recovery.checkpointed());
  }
  {
    auto bound=binding;
    {
      DurableCorrectionJournalV2 corrections(correction_path);
      const auto created=bind_correction_file(binding,corrections);
      assert(created);
      bound=*created;
    }
    const auto bound_path=directory/"bound.gtr";
    {
      DurableCorrectionRecoveryV2 recovery(bound_path,bound);
      ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
      DurableCorrectionJournalV2 corrections(
          correction_path,CorrectionJournalOpenModeV2::RecoverExisting,
          recovery.binding().correction_file);
      oms::DurableReservationLedger oms(oms_path);
      assert(recovery.healthy());
      assert(recovery.reconcile(ingress,corrections,oms)==
             CorrectionFlowStatusV2::Replay);
      assert(recovery.checkpointed());
    }
    std::filesystem::resize_file(bound_path,
        std::filesystem::file_size(bound_path)-4);
    {
      DurableCorrectionRecoveryV2 recovery(bound_path);
      ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
      DurableCorrectionJournalV2 corrections(
          correction_path,CorrectionJournalOpenModeV2::RecoverExisting,
          recovery.binding().correction_file);
      oms::DurableReservationLedger oms(oms_path);
      assert(recovery.healthy() && !recovery.checkpointed());
      assert(recovery.reconcile(ingress,corrections,oms)==
             CorrectionFlowStatusV2::Replay);
      assert(recovery.checkpointed());
    }
    const auto old=directory/"old-correction.gtc";
    std::filesystem::rename(correction_path,old);
    std::filesystem::copy_file(old,correction_path);
    {
      DurableCorrectionRecoveryV2 recovery(bound_path);
      ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
      DurableCorrectionJournalV2 unbound(
          correction_path,CorrectionJournalOpenModeV2::RecoverExisting);
      oms::DurableReservationLedger oms(oms_path);
      assert(unbound.healthy());
      assert(!positions::PositionDeltaProjectionV2::rebuild(
          ingress,unbound,oms,recovery));
      const auto detached=directory/"detached-unbound.gtc";
      std::filesystem::rename(correction_path,detached);
      assert(!bind_correction_file(binding,unbound));
      std::filesystem::rename(detached,correction_path);
    }
    { std::ofstream tail(correction_path,std::ios::binary|std::ios::app);
      tail.write("GTC2",4); }
    const auto replacement_size=std::filesystem::file_size(correction_path);
    DurableCorrectionRecoveryV2 recovery(bound_path);
    assert(recovery.healthy() && recovery.checkpointed());
    assert(recovery.binding().correction_file.inode==bound.correction_file.inode);
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(
        correction_path,CorrectionJournalOpenModeV2::RecoverExisting,
        recovery.binding().correction_file);
    assert(!corrections.healthy());
    assert(std::filesystem::file_size(correction_path)==replacement_size);
    oms::DurableReservationLedger oms(oms_path);
    assert(recovery.reconcile(ingress,corrections,oms)==
           CorrectionFlowStatusV2::Mismatch);
  }
  std::filesystem::remove_all(directory);
}

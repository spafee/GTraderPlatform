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
  enum class SourceAuthority { Ordinary, TypedV9, ReportOnlyV9 };
  enum class V9Fault { None, DetachCorrection, DetachCheckpoint, AppendCorrection };
  struct CorrectionCase {
    SourceAuthority authority{SourceAuthority::TypedV9};
    std::uint64_t booked_reservation{801},booked_order{901};
    V9Fault fault{V9Fault::None};
    bool replacing{},oms_ahead{};
  };
  const auto verify_route=[&](const char* name,const CorrectionCase& options) {
    const bool v9=options.authority!=SourceAuthority::Ordinary;
    bool typed=options.authority==SourceAuthority::TypedV9;
    const auto path=directory/name;
    std::filesystem::create_directories(path);
    const auto wal=path/"source.gtw";
    const IngressStreamV1 stream{1,90,7,42};
    const TradeReportV1 original{
        {700,1,7,90,10,800,700,1},500,901,1,10,4001,7,99,
        contracts::Side::Buy,4,100};
    constexpr std::uint64_t reservation=801,other_reservation=802;
    unsigned verifier_calls=0;
    bool fault_armed=false,fault_injected=false;
    ExecutionIngressJournal* opened_source=nullptr;
    const auto detached=path/"detached";
    const auto replace_file=options.fault==V9Fault::DetachCorrection
        ? "correction.gtc" : "reverse.gtr";
    const auto verifier=[&](const TradeReportV1& report,
                            const IngressReconciliationWitnessV1& witness) {
      using Verification=IngressReconciliationVerificationV1;
      if (report.execution_id!=original.execution_id ||
          witness.authority_bytes!=std::vector<std::uint8_t>{1})
        return Verification(false);
      // The seventh call is the last typed decision before the OMS write.
      if (fault_armed && ++verifier_calls==7) {
        fault_armed=false;
        if (options.fault==V9Fault::AppendCorrection) {
          auto competing=reverse;
          competing.source_event_id=702;
          competing.source_key.event_id=702;
          competing.producer_sequence=12;
          assert(opened_source->commit_raw_correction(competing).ack==
                 AckLevel::DurableCommitted);
        } else {
          const auto named=path/replace_file;
          std::filesystem::rename(named,detached);
          std::ofstream replacement(named);
          assert(replacement);
        }
        fault_injected=true;
      }
      return typed ? Verification::for_external_reservation(reservation)
                   : Verification(true);
    };
    if (v9) {
      {
        ExecutionIngressJournal ingress(wal,stream,{},
            IngressOpenMode::CreateIfMissing,{},
            [](const TradeReportV1&) { return false; });
        assert(ingress.commit_raw_trade(original).status==
               IngressAppendStatus::RawDurable);
      }
      {
        ExecutionIngressJournal pending(wal,stream,{},
            IngressOpenMode::RecoverExisting,{},{},verifier);
        const auto cut=pending.validated_unclassified_raw_cut();
        assert(cut && pending.reconcile_unclassified_raw({1,*cut,{1}}).status==
               IngressAppendStatus::ReconciliationCommitted);
      }
    }
    ExecutionIngressJournal ingress(wal,stream,{},
        v9 ? IngressOpenMode::RecoverExisting : IngressOpenMode::CreateIfMissing,
        {},{},verifier);
    if (!v9)
      assert(ingress.append(original).ack==AckLevel::BusinessApplied);
    opened_source=&ingress;
    DurableCorrectionJournalV2 corrections(path/"correction.gtc");
    oms::DurableReservationLedger oms(path/"orders.omj");
    DurableCorrectionRecoveryV2 recovery(path/"reverse.gtr",binding);
    assert(ingress.healthy() && oms.healthy() && recovery.healthy());
    assert(ingress.recovered_via_reconciliation(10)==v9);
    assert(oms.add({1,options.booked_order,1,10,7,99,8,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(91,1,options.booked_order,1,reservation,4)==oms::Status::Ok);
    assert(oms.reserve_external(94,1,options.booked_order,1,other_reservation,4)==
           oms::Status::Ok);
    assert(oms.apply_external_fill_v2(92,1,7,4001,options.booked_reservation,500,4)==
           oms::Status::Ok);
    auto event=reverse;
    if (options.replacing) {
      event.kind=CorrectionKindV2::Replace;
      event.replacement.emplace();
      auto& replacement=*event.replacement;
      replacement.account_id=original.account_id;
      replacement.instrument_id=original.instrument_id;
      replacement.side=original.side;
      replacement.order_id=original.order_id;
      replacement.order_revision=original.order_revision;
      replacement.quantity_lots=2;
      replacement.price_ticks=99;
    }
    assert(ingress.commit_raw_correction(event).ack==
           AckLevel::DurableCommitted);
    assert(corrections.commit(event)==CorrectionStatusV2::DurableCommitted);
    if (options.oms_ahead) {
      assert(options.replacing && event.replacement);
      assert(oms.replace_external_fill_v2(93,1,7,4001,500,900,
          original.quantity_lots,original.price_ticks,*event.replacement)==
             oms::Status::Ok);
      assert(!recovery.checkpointed());
    }
    const auto oms_cut=oms.journal_position();
    const auto checkpoint=recovery.journal_position();
    assert(oms_cut && checkpoint);
    if (options.fault!=V9Fault::None) {
      fault_armed=true;
      assert(recovery.reconcile(ingress,corrections,oms)==
             CorrectionFlowStatusV2::Mismatch);
      assert(fault_injected);
      if (options.fault!=V9Fault::AppendCorrection)
        std::filesystem::rename(detached,path/replace_file);
      assert(!recovery.checkpointed() &&
             recovery.journal_position()==checkpoint &&
             oms.journal_position()==oms_cut &&
             oms.snapshot(1,options.booked_order)->executed==4);
    } else if ((v9 && (!typed || options.booked_reservation!=reservation)) ||
               options.booked_order!=original.order_id) {
      assert(recovery.reconcile(ingress,corrections,oms)==
             CorrectionFlowStatusV2::Mismatch);
      assert(!recovery.checkpointed() && recovery.journal_position()==checkpoint &&
             oms.journal_position()==oms_cut &&
             oms.snapshot(1,options.booked_order)->executed==4);
    } else {
      if (!options.replacing) {
        std::fstream disk(corrections.path(),
                          std::ios::in|std::ios::out|std::ios::binary);
        disk.seekg(12);
        const int byte=disk.get();
        assert(byte!=std::char_traits<char>::eof());
        disk.seekp(12);
        disk.put(static_cast<char>(byte^1)).flush();
        assert(disk && recovery.reconcile(ingress,corrections,oms)==
                           CorrectionFlowStatusV2::Mismatch);
        assert(!recovery.checkpointed() && recovery.journal_position()==checkpoint &&
               oms.journal_position()==oms_cut);
        disk.seekp(12);
        disk.put(static_cast<char>(byte)).flush();
        assert(disk);
      }
      assert(recovery.reconcile(ingress,corrections,oms)==
             (options.oms_ahead ? CorrectionFlowStatusV2::Replay
                        : CorrectionFlowStatusV2::Applied));
      assert(recovery.checkpointed() &&
             oms.snapshot(1,options.booked_order)->executed==(options.replacing ? 2 : 0));
      assert(recovery.reconcile(ingress,corrections,oms)==
             CorrectionFlowStatusV2::Replay);
      const auto applied_cut=oms.journal_position();
      const auto applied_checkpoint=recovery.journal_position();
      typed=false;
      assert(recovery.reconcile(ingress,corrections,oms)==
             CorrectionFlowStatusV2::Mismatch);
      assert(oms.journal_position()==applied_cut &&
             recovery.journal_position()==applied_checkpoint);
    }
  };
  verify_route("v9-wrong-reservation",{.booked_reservation=802});
  verify_route("v9-report-only",{.authority=SourceAuthority::ReportOnlyV9});
  verify_route("v9-authorized-reservation",{});
  verify_route("v9-authorized-replace",{.replacing=true});
  verify_route("v9-replace-oms-ahead",{.replacing=true,.oms_ahead=true});
  verify_route("v9-detached-correction",{.fault=V9Fault::DetachCorrection});
  verify_route("v9-detached-checkpoint",{.fault=V9Fault::DetachCheckpoint});
  verify_route("v9-competing-correction",{.fault=V9Fault::AppendCorrection});
  verify_route("v9-reservation-on-wrong-order",{.booked_order=902});
  verify_route("ordinary-wrong-order",
               {.authority=SourceAuthority::Ordinary,.booked_order=902});
  // A V9 verifier can change the named WAL after the initial full scan.
  // Preserve the raw V3 bytes and remove only V6 during lookup or replay.
  for (const bool replay:{true,false}) {
    const auto path=directory/(replay ? "v9-truncate-replay" : "v9-truncate-lookup");
    std::filesystem::create_directories(path);
    const auto wal=path/"source.gtw";
    const IngressStreamV1 stream{1,90,7,42};
    const TradeReportV1 original{
        {700,1,7,90,10,800,700,1},500,901,1,10,4001,7,99,
        contracts::Side::Buy,4,100};
    std::uintmax_t raw_end{};
    bool armed=false;
    const auto verifier=[&](const TradeReportV1&,const IngressReconciliationWitnessV1&) {
      if (armed) {
        armed=false;
        std::filesystem::resize_file(wal,raw_end);
      }
      return true;
    };
    {
      ExecutionIngressJournal writer(wal,stream,{},IngressOpenMode::CreateIfMissing,
          {},[](const TradeReportV1&) { return false; });
      assert(writer.commit_raw_trade(original).status==IngressAppendStatus::RawDurable);
    }
    {
      ExecutionIngressJournal pending(wal,stream,{},IngressOpenMode::RecoverExisting,
          {},{},verifier);
      const auto cut=pending.validated_unclassified_raw_cut();
      assert(cut && pending.reconcile_unclassified_raw({1,*cut,{1}}).status==
             IngressAppendStatus::ReconciliationCommitted);
    }
    {
      using Classification=RawCorrectionClassificationStatusV1;
      ExecutionIngressJournal source(wal,stream,{},IngressOpenMode::RecoverExisting,
          {},{},verifier);
      DurableCorrectionJournalV2 logical(path/"correction.gtc");
      assert(source.recovered_via_reconciliation(10));
      assert(source.commit_raw_correction(reverse).ack==AckLevel::DurableCommitted);
      raw_end=std::filesystem::file_size(wal);
      assert(logical.commit(reverse)==CorrectionStatusV2::DurableCommitted);
      assert(source.classify_raw_correction(reverse,logical)==Classification::Classified);
      assert(source.validated_classification_cut(reverse) &&
             std::filesystem::file_size(wal)>raw_end);
      armed=true;
      if (replay) {
        const auto result=source.classify_raw_correction(reverse,logical);
        assert(!armed && std::filesystem::file_size(wal)==raw_end);
        assert(result==Classification::EvidenceUnavailable || result==Classification::IoError);
      } else {
        const auto proof=source.validated_classification_cut(reverse);
        assert(!armed && std::filesystem::file_size(wal)==raw_end);
        assert(!proof);
      }
    }
    ExecutionIngressJournal cold(wal,stream,{},IngressOpenMode::RecoverExisting,
        {},{},verifier);
    assert(cold.healthy() && cold.validated_raw_correction_cut(reverse));
    assert(!cold.validated_classification_cut(reverse) && !cold.validated_complete_prefix_cut());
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

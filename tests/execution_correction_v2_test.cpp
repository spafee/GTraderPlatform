#include <gtrader/execution/correction_v2.hpp>
#include <gtrader/execution/durable_correction_journal_v2.hpp>
#include <gtrader/positions/position_delta_projection_v2.hpp>
#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>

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
std::atomic<bool> fail_sync{false};
dev_t sync_device{};
ino_t sync_inode{};
std::atomic<int> short_write_state{0};
dev_t write_device{};
ino_t write_inode{};
}
extern "C" ssize_t write(int descriptor,const void* bytes,size_t count) {
  using Write=ssize_t (*)(int,const void*,size_t);
  static const Write real_write=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"write");
    Write result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  struct stat info{};
  if (short_write_state.load() && ::fstat(descriptor,&info)==0 &&
      info.st_dev==write_device && info.st_ino==write_inode) {
    if (short_write_state.exchange(2)==1)
      return real_write(descriptor,bytes,count<7 ? count : 7);
    short_write_state=0;
    errno=ENOSPC;
    return -1;
  }
  return real_write(descriptor,bytes,count);
}
extern "C" int fsync(int descriptor) {
  struct stat info{};
  if (fail_sync.load() && ::fstat(descriptor,&info)==0 &&
      info.st_dev==sync_device && info.st_ino==sync_inode) {
    fail_sync=false;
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
  using namespace gtrader::execution;
  ExecutionCorrectionLedgerV2 ledger;
  const ExecutionTargetKeyV2 target{1,7,4001,500};
  const SourceEventKeyV2 original_source{1,90,7,42,700};
  ExecutionCorrectionV2 reverse{
      2,1,7,90,42,11,900,700,target,0,1,CorrectionKindV2::Reverse};
  reverse.source_key={1,90,7,42,2};
  reverse.target_source_key=original_source;
  assert(ledger.append_original(target,4,original_source)==
         CorrectionStatusV2::Applied);
  assert(ledger.append_original({1,7,4001,501},4,original_source)==
         CorrectionStatusV2::IdentityConflict);
  auto reused_original_source=reverse;
  reused_original_source.source_event_id=700;
  reused_original_source.source_key=original_source;
  assert(ledger.apply(reused_original_source)==
         CorrectionStatusV2::IdentityConflict);
  assert(ledger.apply(reverse)==CorrectionStatusV2::Applied);
  assert(ledger.append_original({1,7,4001,503},2,reverse.source_key)==
         CorrectionStatusV2::IdentityConflict);
  assert(ledger.apply(reverse)==CorrectionStatusV2::Replay);
  assert(ledger.effective_lots(target)==0);
  auto conflicting=reverse;
  conflicting.revision=2;
  assert(ledger.apply(conflicting)==CorrectionStatusV2::IdentityConflict);
  auto missing=reverse;
  missing.correction_id=901;
  missing.source_event_id=4;
  missing.source_key.event_id=4;
  missing.target.execution_id=501;
  assert(ledger.apply(missing)==CorrectionStatusV2::MissingTarget);
  auto gap=reverse;
  gap.correction_id=902;
  gap.source_event_id=5;
  gap.source_key.event_id=5;
  gap.predecessor_revision=3;
  gap.revision=4;
  assert(ledger.apply(gap)==CorrectionStatusV2::MissingPredecessor);
  auto wrong_source=reverse;
  wrong_source.correction_id=903;
  wrong_source.source_key.event_id=3;
  wrong_source.source_event_id=3;
  wrong_source.target_source_key.epoch=43;
  assert(ledger.apply(wrong_source)==CorrectionStatusV2::IdentityConflict);
  auto reused_source=reverse;
  reused_source.correction_id=904;
  assert(ledger.apply(reused_source)==CorrectionStatusV2::IdentityConflict);
  auto fork=reverse;
  fork.correction_id=905;
  fork.source_event_id=7;
  fork.source_key.event_id=7;
  assert(ledger.apply(fork)==CorrectionStatusV2::Fork);
  const ExecutionTargetKeyV2 another_session{1,7,4002,502};
  const SourceEventKeyV2 another_original{1,90,8,43,701};
  assert(ledger.append_original(another_session,3,another_original)==
         CorrectionStatusV2::Applied);
  auto scoped=reverse;
  scoped.target=another_session;
  scoped.target_source_key=another_original;
  scoped.target_source_event_id=701;
  scoped.source_event_id=6;
  scoped.source_key={1,90,8,43,6};
  scoped.source_epoch=43;
  assert(ledger.apply(scoped)==CorrectionStatusV2::Applied);
  assert(ledger.effective_lots(another_session)==0);
  std::string pattern="/tmp/gtrader-correction-v2-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const auto path=std::filesystem::path(pattern)/"corrections.gtc";
  {
    DurableCorrectionJournalV2 journal(path);
    assert(journal.healthy());
    assert(journal.commit(reverse)==CorrectionStatusV2::DurableCommitted);
  }
  {
    ExecutionCorrectionLedgerV2 restored;
    assert(restored.append_original(target,4,original_source)==
           CorrectionStatusV2::Applied);
    DurableCorrectionJournalV2 journal(path);
    assert(journal.healthy());
    assert(journal.replay_into(restored)==CorrectionStatusV2::Applied);
    assert(restored.effective_lots(target)==0);
    assert(journal.commit(reverse)==CorrectionStatusV2::Replay);
  }
  const auto committed_size=std::filesystem::file_size(path);
  {
    std::ofstream tail(path,std::ios::binary|std::ios::app);
    tail.write("GTC2",4);
  }
  {
    DurableCorrectionJournalV2 recovered(path);
    assert(recovered.healthy());
    assert(std::filesystem::file_size(path)==committed_size);
  }
  const auto corrupt_path=std::filesystem::path(pattern)/"corrupt.gtc";
  std::filesystem::copy_file(path,corrupt_path);
  {
    std::fstream corrupt(corrupt_path,std::ios::in|std::ios::out|
                                      std::ios::binary);
    corrupt.seekp(32);
    corrupt.put('x');
  }
  {
    DurableCorrectionJournalV2 corrupt(corrupt_path);
    assert(!corrupt.healthy());
  }
  const auto duplicate_path=std::filesystem::path(pattern)/"duplicate.gtc";
  std::filesystem::copy_file(path,duplicate_path);
  {
    std::ifstream input(path,std::ios::binary);
    const std::string frame((std::istreambuf_iterator<char>(input)),
                            std::istreambuf_iterator<char>());
    std::ofstream output(duplicate_path,std::ios::binary|std::ios::app);
    output.write(frame.data(),static_cast<std::streamsize>(frame.size()));
  }
  {
    DurableCorrectionJournalV2 duplicate(duplicate_path);
    assert(!duplicate.healthy());
  }
  const auto ingress_path=std::filesystem::path(pattern)/"original.gtw";
  const auto oms_path=std::filesystem::path(pattern)/"orders.omj";
  const auto checkpoint_path=std::filesystem::path(pattern)/"reverse.gtr";
  {
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(path);
    gtrader::oms::DurableReservationLedger oms(oms_path);
    const TradeReportV1 original{
        {700,1,7,90,10,800,700,1},500,901,1,10,4001,7,99,
        gtrader::contracts::Side::Buy,4,100};
    assert(ingress.append(original).ack==AckLevel::BusinessApplied);
    assert(ingress.commit_raw_correction(reverse).ack==
           AckLevel::DurableCommitted);
    assert(oms.add({1,901,1,10,7,99,4,gtrader::contracts::Side::Buy})==
           gtrader::oms::Status::Ok);
    assert(oms.reserve_external(91,1,901,1,801,4)==gtrader::oms::Status::Ok);
    assert(oms.apply_external_fill_v2(92,1,7,4001,801,500,4)==
           gtrader::oms::Status::Ok);
    assert(!gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,oms));
    assert(oms.reverse_external_fill_v2(93,1,7,4001,500,900,4)==
           gtrader::oms::Status::Ok);
    assert(!gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,oms));
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        checkpoint_path,gtrader::execution_flow::CorrectionBindingV2{
            target,original_source,reverse.source_key,900,93});
    assert(checkpoint.reconcile(ingress,corrections,oms)==
           gtrader::execution_flow::CorrectionFlowStatusV2::Replay);
    const auto projected=gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,oms,checkpoint);
    assert(projected && projected->delta_lots(1,10,99)==0);
  }
  {
    const auto pending_path=std::filesystem::path(pattern)/"pending-original.gtw";
    std::filesystem::copy_file(ingress_path,pending_path);
    ExecutionIngressJournal ingress(pending_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(path);
    gtrader::oms::DurableReservationLedger oms(oms_path);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        checkpoint_path);
    assert(gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,oms,checkpoint));
    TradeReportV1 pending{
        {701,1,7,90,12,800,700,1},501,901,1,10,4001,7,99,
        gtrader::contracts::Side::Buy,4,100};
    assert(ingress.commit_durable(pending).ack==AckLevel::DurableCommitted);
    assert(!gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,oms,checkpoint));
  }
  {
    ExecutionIngressJournal missing(
        std::filesystem::path(pattern)/"missing-original.gtw",{1,90,7,42});
    DurableCorrectionJournalV2 corrections(path);
    gtrader::oms::DurableReservationLedger oms(oms_path);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        checkpoint_path);
    assert(!gtrader::positions::PositionDeltaProjectionV2::rebuild(
        missing,corrections,oms,checkpoint));
  }
  {
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 absent(
        std::filesystem::path(pattern)/"absent-correction.gtc");
    gtrader::oms::DurableReservationLedger oms(oms_path);
    assert(!gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,absent,oms));
  }
  {
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(path);
    gtrader::oms::DurableReservationLedger oms(oms_path);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        checkpoint_path);
    const auto rebuilt=gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,oms,checkpoint);
    assert(rebuilt && rebuilt->delta_lots(1,10,99)==0);
    assert(oms.snapshot(1,901)->executed==0);
    assert(oms.reverse_external_fill_v2(94,1,7,4001,500,900,4)==
           gtrader::oms::Status::Replay);
  }
  {
    const auto stale_path=std::filesystem::path(pattern)/"stale-original.gtw";
    const auto detached_path=std::filesystem::path(pattern)/"detached-original.gtw";
    std::filesystem::copy_file(ingress_path,stale_path);
    ExecutionIngressJournal stale(stale_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(path);
    gtrader::oms::DurableReservationLedger oms(oms_path);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        checkpoint_path);
    std::filesystem::rename(stale_path,detached_path);
    { std::ofstream replacement(stale_path); }
    assert(!gtrader::positions::PositionDeltaProjectionV2::rebuild(
        stale,corrections,oms,checkpoint));
  }
  {
    const auto stale_path=std::filesystem::path(pattern)/"stale-correction.gtc";
    const auto detached_path=std::filesystem::path(pattern)/"detached-correction.gtc";
    std::filesystem::copy_file(path,stale_path);
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 stale(stale_path);
    gtrader::oms::DurableReservationLedger oms(oms_path);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        checkpoint_path);
    std::filesystem::rename(stale_path,detached_path);
    { std::ofstream replacement(stale_path); }
    assert(!gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,stale,oms,checkpoint));
  }
  {
    const auto stale_path=std::filesystem::path(pattern)/"stale-orders.omj";
    const auto detached_path=std::filesystem::path(pattern)/"detached-orders.omj";
    std::filesystem::copy_file(oms_path,stale_path);
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(path);
    gtrader::oms::DurableReservationLedger stale(stale_path);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        checkpoint_path);
    std::filesystem::rename(stale_path,detached_path);
    { std::ofstream replacement(stale_path); }
    assert(!gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,stale,checkpoint));
  }
  {
    const auto wrong_oms_path=std::filesystem::path(pattern)/"wrong-order.omj";
    ExecutionIngressJournal ingress(ingress_path,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(path);
    gtrader::oms::DurableReservationLedger wrong(wrong_oms_path);
    assert(wrong.add({1,902,1,20,7,99,4,gtrader::contracts::Side::Buy})==
           gtrader::oms::Status::Ok);
    assert(wrong.reserve_external(101,1,902,1,802,4)==
           gtrader::oms::Status::Ok);
    assert(wrong.apply_external_fill_v2(102,1,7,4001,802,500,4)==
           gtrader::oms::Status::Ok);
    assert(wrong.reverse_external_fill_v2(103,1,7,4001,500,900,4)==
           gtrader::oms::Status::Ok);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        checkpoint_path);
    assert(!gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,wrong,checkpoint));
  }
  const auto uncertain_path=std::filesystem::path(pattern)/"uncertain.gtc";
  {
    DurableCorrectionJournalV2 journal(uncertain_path);
    assert(journal.healthy());
    struct stat info{};
    assert(::stat(uncertain_path.c_str(),&info)==0);
    sync_device=info.st_dev;
    sync_inode=info.st_ino;
    fail_sync=true;
    assert(journal.commit(reverse)==CorrectionStatusV2::IoError);
    assert(!journal.healthy());
  }
  {
    DurableCorrectionJournalV2 recovered(uncertain_path);
    assert(recovered.healthy()); // complete unacknowledged frame may survive
    assert(recovered.commit(reverse)==CorrectionStatusV2::Replay);
  }
  const auto short_path=std::filesystem::path(pattern)/"short.gtc";
  {
    DurableCorrectionJournalV2 journal(short_path);
    assert(journal.healthy());
    struct stat info{};
    assert(::stat(short_path.c_str(),&info)==0);
    write_device=info.st_dev;
    write_inode=info.st_ino;
    short_write_state=1;
    assert(journal.commit(reverse)==CorrectionStatusV2::IoError);
    assert(!journal.healthy());
    assert(short_write_state==0);
  }
  {
    DurableCorrectionJournalV2 recovered(short_path);
    assert(recovered.healthy());
    assert(std::filesystem::file_size(short_path)==0);
    assert(recovered.commit(reverse)==CorrectionStatusV2::DurableCommitted);
  }
  std::filesystem::remove_all(pattern);
}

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
std::atomic<bool> replace_source_on_sync{false};
dev_t replace_sync_device{};
ino_t replace_sync_inode{};
std::string replace_source_path;
std::string replace_source_copy_path;
std::string replace_source_displaced_path;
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
  if (replace_source_on_sync.load() && ::fstat(descriptor,&info)==0 &&
      info.st_dev==replace_sync_device && info.st_ino==replace_sync_inode) {
    replace_source_on_sync=false;
    if (::rename(replace_source_path.c_str(),
                 replace_source_displaced_path.c_str())!=0 ||
        ::rename(replace_source_copy_path.c_str(),
                 replace_source_path.c_str())!=0) {
      errno=EIO;
      return -1;
    }
  }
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
  {
    const auto absent=std::filesystem::temp_directory_path()/
        ("gtrader-missing-gtc2-"+std::to_string(::getpid()));
    std::filesystem::remove(absent);
    DurableCorrectionJournalV2 recovering(
        absent,CorrectionJournalOpenModeV2::RecoverExisting);
    assert(!recovering.healthy());
    assert(!std::filesystem::exists(absent));
    { std::ofstream empty(absent,std::ios::binary); }
    DurableCorrectionJournalV2 empty_recovery(
        absent,CorrectionJournalOpenModeV2::RecoverExisting);
    assert(!empty_recovery.healthy());
    std::filesystem::remove(absent);
    { std::ofstream torn(absent,std::ios::binary);
      torn.write("GTC2",4); }
    DurableCorrectionJournalV2 torn_recovery(
        absent,CorrectionJournalOpenModeV2::RecoverExisting);
    assert(!torn_recovery.healthy());
    assert(std::filesystem::file_size(absent)==4);
    std::filesystem::remove(absent);
  }
  {
    const auto path=std::filesystem::temp_directory_path()/
        ("gtrader-prepared-gtc2-"+std::to_string(::getpid()));
    const auto retired=path.string()+".original";
    CorrectionFileIdentityV2 identity{};
    {
      DurableCorrectionJournalV2 created(path);
      const auto file=created.file_identity();
      assert(file);
      identity=*file;
    }
    {
      DurableCorrectionJournalV2 unbound(path,CorrectionJournalOpenModeV2::RecoverPrepared);
      assert(!unbound.healthy());
      DurableCorrectionJournalV2 prepared(path,
          CorrectionJournalOpenModeV2::RecoverPrepared,identity);
      assert(prepared.healthy() && prepared.records().empty());
    }
    { std::ofstream torn(path,std::ios::binary|std::ios::app);
      torn.write("GTC2",4); }
    {
      DurableCorrectionJournalV2 torn(path,CorrectionJournalOpenModeV2::RecoverPrepared,
                                      identity);
      assert(!torn.healthy() && std::filesystem::file_size(path)==4);
    }
    std::filesystem::rename(path,retired);
    { std::ofstream replacement(path,std::ios::binary); }
    {
      DurableCorrectionJournalV2 replaced(path,
          CorrectionJournalOpenModeV2::RecoverPrepared,identity);
      assert(!replaced.healthy() && std::filesystem::file_size(path)==0);
    }
    std::filesystem::remove(path);
    std::filesystem::remove(retired);
    DurableCorrectionJournalV2 missing(path,CorrectionJournalOpenModeV2::RecoverPrepared,
                                       identity);
    assert(!missing.healthy() && !std::filesystem::exists(path));
  }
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
  ExecutionCorrectionLedgerV2 replacements;
  assert(replacements.append_original(target,4,original_source)==
         CorrectionStatusV2::Applied);
  auto replace=reverse;
  replace.source_event_id=3;
  replace.source_key.event_id=3;
  replace.correction_id=903;
  replace.kind=CorrectionKindV2::Replace;
  replace.replacement=gtrader::contracts::ReplacementTradeV2{
      10,99,gtrader::contracts::Side::Buy,901,1,3,101};
  assert(replacements.apply(replace)==CorrectionStatusV2::Applied);
  assert(replacements.effective_lots(target)==3);
  assert(replacements.apply(replace)==CorrectionStatusV2::Replay);
  auto changed_price=replace;
  changed_price.replacement->price_ticks=102;
  assert(replacements.apply(changed_price)==
         CorrectionStatusV2::IdentityConflict);
  auto invalid_replace=replace;
  invalid_replace.replacement->quantity_lots=0;
  assert(!ExecutionCorrectionLedgerV2::valid_event(invalid_replace));
  invalid_replace=replace;
  invalid_replace.replacement->price_ticks=0;
  assert(!ExecutionCorrectionLedgerV2::valid_event(invalid_replace));
  std::string pattern="/tmp/gtrader-correction-v2-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const auto path=std::filesystem::path(pattern)/"corrections.gtc";
  const auto replace_journal_path=std::filesystem::path(pattern)/"replace.gtc";
  const auto replace_ingress_path=std::filesystem::path(pattern)/"replace.gtw";
  {
    DurableCorrectionJournalV2 journal(replace_journal_path);
    assert(journal.commit(replace)==CorrectionStatusV2::DurableCommitted);
    assert(journal.commit(changed_price)==
           CorrectionStatusV2::IdentityConflict);
    ExecutionIngressJournal raw(replace_ingress_path,{1,90,7,42});
    assert(raw.commit_raw_correction(replace).ack==AckLevel::DurableCommitted);
    assert(raw.commit_raw_correction(changed_price).status==
           IngressAppendStatus::IdentityConflict);
  }
  {
    DurableCorrectionJournalV2 journal(replace_journal_path);
    assert(journal.healthy() && journal.records().size()==1);
    assert(journal.records().front().tie()==replace.tie());
    assert(journal.commit(replace)==CorrectionStatusV2::Replay);
    ExecutionIngressJournal raw(replace_ingress_path,{1,90,7,42});
    assert(raw.healthy() && raw.raw_corrections().size()==1);
    assert(raw.raw_corrections().front().tie()==replace.tie());
    assert(raw.commit_raw_correction(replace).status==IngressAppendStatus::Replay);
  }
  {
    const auto torn_path=std::filesystem::path(pattern)/"torn-replace.gtc";
    std::filesystem::copy_file(replace_journal_path,torn_path);
    std::filesystem::resize_file(torn_path,
                                 std::filesystem::file_size(torn_path)-4);
    DurableCorrectionJournalV2 torn(torn_path);
    assert(torn.healthy() && torn.records().empty());
    assert(std::filesystem::file_size(torn_path)==0);
  }
  {
    const auto corrupt_path=std::filesystem::path(pattern)/"corrupt-replace.gtc";
    std::filesystem::copy_file(replace_journal_path,corrupt_path);
    std::fstream corrupt(corrupt_path,std::ios::in|std::ios::out|
                                     std::ios::binary);
    corrupt.seekp(30);
    corrupt.put('x');
    corrupt.close();
    DurableCorrectionJournalV2 reopened(corrupt_path);
    assert(!reopened.healthy());
  }
  {
    const auto torn_path=std::filesystem::path(pattern)/"torn-replace.gtw";
    std::filesystem::copy_file(replace_ingress_path,torn_path);
    std::filesystem::resize_file(torn_path,
                                 std::filesystem::file_size(torn_path)-4);
    ExecutionIngressJournal torn(torn_path,{1,90,7,42});
    assert(torn.healthy() && torn.raw_corrections().empty());
    assert(std::filesystem::file_size(torn_path)==0);
  }
  {
    const auto corrupt_path=std::filesystem::path(pattern)/"corrupt-replace.gtw";
    std::filesystem::copy_file(replace_ingress_path,corrupt_path);
    std::fstream corrupt(corrupt_path,std::ios::in|std::ios::out|
                                     std::ios::binary);
    corrupt.seekp(30);
    corrupt.put('x');
    corrupt.close();
    ExecutionIngressJournal reopened(corrupt_path,{1,90,7,42});
    assert(!reopened.healthy());
  }
  {
    const auto mixed_path=std::filesystem::path(pattern)/"mixed-corrections.gtc";
    auto scoped_replace=scoped;
    scoped_replace.kind=CorrectionKindV2::Replace;
    scoped_replace.replacement=gtrader::contracts::ReplacementTradeV2{
        20,99,gtrader::contracts::Side::Sell,902,1,2,102};
    {
      DurableCorrectionJournalV2 mixed(mixed_path);
      assert(mixed.commit(reverse)==CorrectionStatusV2::DurableCommitted);
      assert(mixed.commit(scoped_replace)==
             CorrectionStatusV2::DurableCommitted);
    }
    DurableCorrectionJournalV2 restored(mixed_path);
    assert(restored.healthy() && restored.records().size()==2);
    assert(restored.records()[0].tie()==reverse.tie());
    assert(restored.records()[1].tie()==scoped_replace.tie());
  }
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
    const auto guarded=std::filesystem::path(pattern)/"guarded-corrections.gtc";
    const auto old=std::filesystem::path(pattern)/"guarded-old.gtc";
    std::filesystem::copy_file(path,guarded);
    struct stat expected{};
    assert(::stat(guarded.c_str(),&expected)==0);
    const CorrectionFileIdentityV2 identity{
        static_cast<std::uint64_t>(expected.st_dev),
        static_cast<std::uint64_t>(expected.st_ino)};
    { DurableCorrectionJournalV2 original(
          guarded,CorrectionJournalOpenModeV2::RecoverExisting,identity);
      assert(original.healthy()); }
    std::filesystem::rename(guarded,old);
    std::filesystem::copy_file(old,guarded);
    { std::ofstream tail(guarded,std::ios::binary|std::ios::app);
      tail.write("GTC2",4); }
    const auto before=std::filesystem::file_size(guarded);
    DurableCorrectionJournalV2 swapped(
        guarded,CorrectionJournalOpenModeV2::RecoverExisting,identity);
    assert(!swapped.healthy());
    assert(std::filesystem::file_size(guarded)==before);
  }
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
  const auto replace_flow_ingress=std::filesystem::path(pattern)/"replace-flow.gtw";
  const auto replace_flow_corrections=std::filesystem::path(pattern)/"replace-flow.gtc";
  const auto replace_flow_oms=std::filesystem::path(pattern)/"replace-flow.omj";
  const auto replace_flow_checkpoint=std::filesystem::path(pattern)/"replace-flow.gtr";
  {
    ExecutionIngressJournal ingress(replace_flow_ingress,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(replace_flow_corrections);
    gtrader::oms::DurableReservationLedger oms(replace_flow_oms);
    const TradeReportV1 original{
        {700,1,7,90,10,800,700,1},500,901,1,10,4001,7,99,
        gtrader::contracts::Side::Buy,4,100};
    assert(ingress.append(original).ack==AckLevel::BusinessApplied);
    assert(oms.add({1,901,1,10,7,99,10,gtrader::contracts::Side::Buy})==
           gtrader::oms::Status::Ok);
    assert(oms.reserve_external(301,1,901,1,801,10)==gtrader::oms::Status::Ok);
    assert(oms.apply_external_fill_v2(302,1,7,4001,801,500,4)==
           gtrader::oms::Status::Ok);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        replace_flow_checkpoint,
        gtrader::execution_flow::CorrectionBindingV2{
            target,original_source,replace.source_key,replace.correction_id,303});
    assert(ingress.commit_raw_correction(replace).ack==AckLevel::DurableCommitted);
    assert(corrections.commit(replace)==CorrectionStatusV2::DurableCommitted);
    assert(!gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,oms,checkpoint));
    assert(checkpoint.reconcile(ingress,corrections,oms)==
           gtrader::execution_flow::CorrectionFlowStatusV2::Applied);
    assert(oms.snapshot(1,901)->executed==3);
    const auto projected=gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,oms,checkpoint);
    assert(projected && projected->delta_lots(1,10,99)==3);
  }
  const auto rejected_ingress=std::filesystem::path(pattern)/"replace-rejected.gtw";
  const auto rejected_corrections=std::filesystem::path(pattern)/"replace-rejected.gtc";
  const auto rejected_oms=std::filesystem::path(pattern)/"replace-rejected.omj";
  const auto rejected_checkpoint=std::filesystem::path(pattern)/"replace-rejected.gtr";
  {
    ExecutionIngressJournal ingress(rejected_ingress,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(rejected_corrections);
    gtrader::oms::DurableReservationLedger oms(rejected_oms);
    const TradeReportV1 original{
        {700,1,7,90,10,800,700,1},500,901,1,10,4001,7,99,
        gtrader::contracts::Side::Buy,4,100};
    assert(ingress.append(original).ack==AckLevel::BusinessApplied);
    auto impossible=replace;
    impossible.replacement->quantity_lots=5;
    assert(ingress.commit_raw_correction(impossible).ack==
           AckLevel::DurableCommitted);
    assert(corrections.commit(impossible)==CorrectionStatusV2::DurableCommitted);
    assert(oms.add({1,901,1,10,7,99,4,gtrader::contracts::Side::Buy})==
           gtrader::oms::Status::Ok);
    assert(oms.reserve_external(401,1,901,1,801,4)==gtrader::oms::Status::Ok);
    assert(oms.apply_external_fill_v2(402,1,7,4001,801,500,4)==
           gtrader::oms::Status::Ok);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        rejected_checkpoint,
        gtrader::execution_flow::CorrectionBindingV2{
            target,original_source,replace.source_key,replace.correction_id,403});
    assert(checkpoint.reconcile(ingress,corrections,oms)==
           gtrader::execution_flow::CorrectionFlowStatusV2::OmsRejected);
    assert(!checkpoint.checkpointed());
    assert(!gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,oms,checkpoint));
  }
  {
    ExecutionIngressJournal ingress(rejected_ingress,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(rejected_corrections);
    gtrader::oms::DurableReservationLedger oms(rejected_oms);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        rejected_checkpoint);
    assert(checkpoint.reconcile(ingress,corrections,oms)==
           gtrader::execution_flow::CorrectionFlowStatusV2::OmsRejected);
    assert(oms.snapshot(1,901)->executed==4);
  }
  const auto uncertain_replace_ingress=
      std::filesystem::path(pattern)/"replace-uncertain.gtw";
  const auto uncertain_replace_corrections=
      std::filesystem::path(pattern)/"replace-uncertain.gtc";
  const auto uncertain_replace_oms=
      std::filesystem::path(pattern)/"replace-uncertain.omj";
  const auto uncertain_replace_checkpoint=
      std::filesystem::path(pattern)/"replace-uncertain.gtr";
  std::filesystem::copy_file(replace_flow_ingress,uncertain_replace_ingress);
  std::filesystem::copy_file(replace_flow_corrections,
                             uncertain_replace_corrections);
  {
    ExecutionIngressJournal ingress(uncertain_replace_ingress,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(uncertain_replace_corrections);
    gtrader::oms::DurableReservationLedger oms(uncertain_replace_oms);
    assert(oms.add({1,901,1,10,7,99,10,gtrader::contracts::Side::Buy})==
           gtrader::oms::Status::Ok);
    assert(oms.reserve_external(501,1,901,1,801,10)==gtrader::oms::Status::Ok);
    assert(oms.apply_external_fill_v2(502,1,7,4001,801,500,4)==
           gtrader::oms::Status::Ok);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        uncertain_replace_checkpoint,
        gtrader::execution_flow::CorrectionBindingV2{
            target,original_source,replace.source_key,replace.correction_id,503});
    struct stat info{};
    assert(::stat(uncertain_replace_checkpoint.c_str(),&info)==0);
    sync_device=info.st_dev;
    sync_inode=info.st_ino;
    fail_sync=true;
    assert(checkpoint.reconcile(ingress,corrections,oms)==
           gtrader::execution_flow::CorrectionFlowStatusV2::CheckpointIoError);
    assert(!checkpoint.healthy() && !fail_sync.load());
    assert(oms.snapshot(1,901)->executed==3);
  }
  std::filesystem::resize_file(uncertain_replace_checkpoint,
      std::filesystem::file_size(uncertain_replace_checkpoint)-4);
  {
    ExecutionIngressJournal ingress(uncertain_replace_ingress,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(uncertain_replace_corrections);
    gtrader::oms::DurableReservationLedger oms(uncertain_replace_oms);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        uncertain_replace_checkpoint);
    assert(checkpoint.healthy() && !checkpoint.checkpointed());
    assert(checkpoint.reconcile(ingress,corrections,oms)==
           gtrader::execution_flow::CorrectionFlowStatusV2::Replay);
    assert(checkpoint.checkpointed());
    assert(oms.snapshot(1,901)->executed==3);
    const auto projected=gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,oms,checkpoint);
    assert(projected && projected->delta_lots(1,10,99)==3);
  }
  const auto uncertain_oms_ingress=
      std::filesystem::path(pattern)/"replace-oms-uncertain.gtw";
  const auto uncertain_oms_corrections=
      std::filesystem::path(pattern)/"replace-oms-uncertain.gtc";
  const auto uncertain_oms_path=
      std::filesystem::path(pattern)/"replace-oms-uncertain.omj";
  const auto uncertain_oms_checkpoint=
      std::filesystem::path(pattern)/"replace-oms-uncertain.gtr";
  std::filesystem::copy_file(replace_flow_ingress,uncertain_oms_ingress);
  std::filesystem::copy_file(replace_flow_corrections,uncertain_oms_corrections);
  {
    ExecutionIngressJournal ingress(uncertain_oms_ingress,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(uncertain_oms_corrections);
    gtrader::oms::DurableReservationLedger oms(uncertain_oms_path);
    assert(oms.add({1,901,1,10,7,99,10,gtrader::contracts::Side::Buy})==
           gtrader::oms::Status::Ok);
    assert(oms.reserve_external(601,1,901,1,801,10)==gtrader::oms::Status::Ok);
    assert(oms.apply_external_fill_v2(602,1,7,4001,801,500,4)==
           gtrader::oms::Status::Ok);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        uncertain_oms_checkpoint,
        gtrader::execution_flow::CorrectionBindingV2{
            target,original_source,replace.source_key,replace.correction_id,603});
    struct stat info{};
    assert(::stat(uncertain_oms_path.c_str(),&info)==0);
    sync_device=info.st_dev;
    sync_inode=info.st_ino;
    fail_sync=true;
    assert(checkpoint.reconcile(ingress,corrections,oms)==
           gtrader::execution_flow::CorrectionFlowStatusV2::OmsRecoveryRequired);
    assert(!oms.healthy() && !checkpoint.checkpointed());
    assert(!fail_sync.load());
  }
  const auto raced_ingress=std::filesystem::path(pattern)/"replace-raced.gtw";
  const auto raced_ingress_copy=std::filesystem::path(pattern)/"replace-raced-copy.gtw";
  const auto raced_ingress_displaced=std::filesystem::path(pattern)/"replace-raced-old.gtw";
  const auto raced_corrections=std::filesystem::path(pattern)/"replace-raced.gtc";
  const auto raced_oms_path=std::filesystem::path(pattern)/"replace-raced.omj";
  const auto raced_checkpoint=std::filesystem::path(pattern)/"replace-raced.gtr";
  std::filesystem::copy_file(replace_flow_ingress,raced_ingress);
  std::filesystem::copy_file(raced_ingress,raced_ingress_copy);
  std::filesystem::copy_file(replace_flow_corrections,raced_corrections);
  {
    ExecutionIngressJournal ingress(raced_ingress,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(raced_corrections);
    gtrader::oms::DurableReservationLedger oms(raced_oms_path);
    assert(oms.add({1,901,1,10,7,99,10,gtrader::contracts::Side::Buy})==
           gtrader::oms::Status::Ok);
    assert(oms.reserve_external(701,1,901,1,801,10)==
           gtrader::oms::Status::Ok);
    assert(oms.apply_external_fill_v2(702,1,7,4001,801,500,4)==
           gtrader::oms::Status::Ok);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        raced_checkpoint,
        gtrader::execution_flow::CorrectionBindingV2{
            target,original_source,replace.source_key,replace.correction_id,703});
    struct stat info{};
    assert(::stat(raced_oms_path.c_str(),&info)==0);
    replace_sync_device=info.st_dev;
    replace_sync_inode=info.st_ino;
    replace_source_path=raced_ingress.string();
    replace_source_copy_path=raced_ingress_copy.string();
    replace_source_displaced_path=raced_ingress_displaced.string();
    replace_source_on_sync=true;
    assert(checkpoint.reconcile(ingress,corrections,oms)==
           gtrader::execution_flow::CorrectionFlowStatusV2::Mismatch);
    assert(!replace_source_on_sync && !checkpoint.checkpointed());
    assert(oms.snapshot(1,901)->executed==3);
    assert(!gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,oms,checkpoint));
    std::filesystem::remove(raced_ingress);
    std::filesystem::rename(raced_ingress_displaced,raced_ingress);
    assert(checkpoint.reconcile(ingress,corrections,oms)==
           gtrader::execution_flow::CorrectionFlowStatusV2::Replay);
    const auto projected=gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,oms,checkpoint);
    assert(projected && projected->delta_lots(1,10,99)==3);
  }
  {
    ExecutionIngressJournal ingress(uncertain_oms_ingress,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(uncertain_oms_corrections);
    gtrader::oms::DurableReservationLedger oms(uncertain_oms_path);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        uncertain_oms_checkpoint);
    assert(oms.healthy() && oms.snapshot(1,901)->executed==3);
    assert(checkpoint.reconcile(ingress,corrections,oms)==
           gtrader::execution_flow::CorrectionFlowStatusV2::Replay);
    assert(checkpoint.checkpointed());
    assert(oms.snapshot(1,901)->executed==3);
  }
  {
    const auto sell_ingress=std::filesystem::path(pattern)/"replace-sell.gtw";
    const auto sell_corrections=std::filesystem::path(pattern)/"replace-sell.gtc";
    const auto sell_oms=std::filesystem::path(pattern)/"replace-sell.omj";
    const auto sell_checkpoint=std::filesystem::path(pattern)/"replace-sell.gtr";
    ExecutionIngressJournal ingress(sell_ingress,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(sell_corrections);
    gtrader::oms::DurableReservationLedger oms(sell_oms);
    const ExecutionTargetKeyV2 sell_target{1,7,4001,501};
    const SourceEventKeyV2 sell_original_source{1,90,7,42,710};
    const TradeReportV1 original{
        {710,1,7,90,20,800,700,1},501,902,1,20,4001,7,99,
        gtrader::contracts::Side::Sell,4,100};
    auto sell_replace=replace;
    sell_replace.source_event_id=711;
    sell_replace.source_key.event_id=711;
    sell_replace.producer_sequence=21;
    sell_replace.correction_id=904;
    sell_replace.target_source_event_id=710;
    sell_replace.target_source_key=sell_original_source;
    sell_replace.target=sell_target;
    sell_replace.replacement=gtrader::contracts::ReplacementTradeV2{
        20,99,gtrader::contracts::Side::Sell,902,1,5,101};
    assert(ingress.append(original).ack==AckLevel::BusinessApplied);
    assert(ingress.commit_raw_correction(sell_replace).ack==
           AckLevel::DurableCommitted);
    assert(corrections.commit(sell_replace)==CorrectionStatusV2::DurableCommitted);
    assert(oms.add({1,902,1,20,7,99,10,gtrader::contracts::Side::Sell})==
           gtrader::oms::Status::Ok);
    assert(oms.reserve_external(701,1,902,1,802,10)==gtrader::oms::Status::Ok);
    assert(oms.apply_external_fill_v2(702,1,7,4001,802,501,4)==
           gtrader::oms::Status::Ok);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        sell_checkpoint,gtrader::execution_flow::CorrectionBindingV2{
            sell_target,sell_original_source,sell_replace.source_key,904,703});
    assert(checkpoint.reconcile(ingress,corrections,oms)==
           gtrader::execution_flow::CorrectionFlowStatusV2::Applied);
    assert(oms.snapshot(1,902)->executed==5);
    const auto projected=gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,oms,checkpoint);
    assert(projected && projected->delta_lots(1,20,99)==-5);
  }
  {
    ExecutionIngressJournal ingress(replace_flow_ingress,{1,90,7,42});
    DurableCorrectionJournalV2 corrections(replace_flow_corrections);
    gtrader::oms::DurableReservationLedger oms(replace_flow_oms);
    gtrader::execution_flow::DurableCorrectionRecoveryV2 checkpoint(
        replace_flow_checkpoint);
    assert(checkpoint.reconcile(ingress,corrections,oms)==
           gtrader::execution_flow::CorrectionFlowStatusV2::Replay);
    assert(oms.snapshot(1,901)->executed==3);
    const auto projected=gtrader::positions::PositionDeltaProjectionV2::rebuild(
        ingress,corrections,oms,checkpoint);
    assert(projected && projected->delta_lots(1,10,99)==3);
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

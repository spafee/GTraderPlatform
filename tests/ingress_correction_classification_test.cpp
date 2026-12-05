#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/execution/durable_correction_journal_v2.hpp>
#include <gtrader/contracts/external_cancel_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {
std::atomic<bool> fail_gtc_sync{false};
std::atomic<bool> count_gtc_sync{false};
std::atomic<unsigned> gtc_sync_count{0};
dev_t gtc_device{};
ino_t gtc_inode{};
using namespace gtrader;
constexpr execution::IngressStreamV1 stream{1,90,7,42};

execution::TradeReportV1 report(std::uint64_t event,
                                std::uint64_t sequence,
                                std::uint64_t execution) {
  return {{event,1,7,90,sequence,800,700,1},execution,101,3,10,4001,
          7,99,contracts::Side::Buy,4,12345};
}
execution::ExecutionCorrectionV2 reverse(std::uint64_t event,
                                         std::uint64_t sequence,
                                         std::uint64_t correction_id,
                                         std::uint64_t target_event,
                                         std::uint64_t target_execution) {
  execution::ExecutionCorrectionV2 value{
      event,1,7,90,42,sequence,correction_id,target_event,
      {1,7,4001,target_execution},0,1,execution::CorrectionKindV2::Reverse};
  value.source_key={1,90,7,42,event};
  value.target_source_key={1,90,7,42,target_event};
  return value;
}
} // namespace

extern "C" int fsync(int fd) {
  struct stat info{};
  if ((fail_gtc_sync.load() || count_gtc_sync.load()) &&
      ::fstat(fd,&info)==0 && info.st_dev==gtc_device &&
      info.st_ino==gtc_inode) {
    if (count_gtc_sync.load()) ++gtc_sync_count;
    if (fail_gtc_sync.load()) {
      errno=EIO;
      return -1;
    }
  }
  using Sync=int (*)(int);
  static const Sync real_sync=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"fsync");
    Sync result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  return real_sync ? real_sync(fd) : -1;
}

int main() {
  namespace fs=std::filesystem;
  using namespace gtrader;
  using Classification=execution::RawCorrectionClassificationStatusV1;
  std::string pattern="/tmp/gtrader-classification-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const auto wal=dir/"source.gtw";
  const auto gtc=dir/"corrections.gtc";
  const auto torn=dir/"torn.gtw";
  const auto corrupt=dir/"corrupt.gtw";
  const auto duplicate=dir/"duplicate.gtw";
  const auto first=reverse(2,11,900,1,500);
  const auto second=reverse(4,13,901,3,501);
  {
    execution::ExecutionIngressJournal ingress(wal,stream);
    execution::DurableCorrectionJournalV2 corrections(gtc);
    assert(ingress.append(report(1,10,500)).ack==
           execution::AckLevel::BusinessApplied);
    assert(ingress.commit_raw_correction(first).ack==
           execution::AckLevel::DurableCommitted);
    assert(ingress.append(report(3,12,501)).ack==
           execution::AckLevel::BusinessApplied);
    assert(ingress.last_durable_sequence()==12 &&
           ingress.last_classified_sequence()==10);
    assert(!ingress.validated_correction_visibility_cut(first));
    assert(ingress.classify_raw_correction(first,corrections)==
           Classification::EvidenceUnavailable);
    assert(corrections.commit(first)==
           execution::CorrectionStatusV2::DurableCommitted);
    {
      const int fd=::open(gtc.c_str(),O_RDWR);
      assert(fd>=0);
      std::uint8_t saved{};
      assert(::pread(fd,&saved,1,20)==1);
      const std::uint8_t changed=saved^1;
      assert(::pwrite(fd,&changed,1,20)==1 && ::fsync(fd)==0);
      assert(ingress.classify_raw_correction(first,corrections)==
             Classification::EvidenceUnavailable);
      assert(::pwrite(fd,&saved,1,20)==1 && ::fsync(fd)==0);
      assert(::close(fd)==0);
    }
    {
      const auto alternate_path=dir/"alternate.gtw";
      execution::ExecutionIngressJournal alternate(alternate_path,stream);
      assert(alternate.append(report(1,10,500)).ack==
             execution::AckLevel::BusinessApplied);
      assert(alternate.commit_raw_correction(first).ack==
             execution::AckLevel::DurableCommitted);
      assert(alternate.append(report(3,12,777)).ack==
             execution::AckLevel::BusinessApplied);
      const auto size=fs::file_size(wal);
      assert(size==fs::file_size(alternate_path));
      const int original_fd=::open(wal.c_str(),O_RDWR);
      const int alternate_fd=::open(alternate_path.c_str(),O_RDONLY);
      assert(original_fd>=0 && alternate_fd>=0);
      std::vector<std::uint8_t> saved(160),replacement(160);
      const auto at=static_cast<off_t>(size-160);
      assert(::pread(original_fd,saved.data(),saved.size(),at)==160);
      assert(::pread(alternate_fd,replacement.data(),replacement.size(),at)==160);
      assert(::pwrite(original_fd,replacement.data(),replacement.size(),at)==160);
      assert(::fsync(original_fd)==0);
      assert(ingress.classify_raw_correction(first,corrections)==
             Classification::EvidenceUnavailable);
      assert(::pwrite(original_fd,saved.data(),saved.size(),at)==160);
      assert(::fsync(original_fd)==0);
      assert(::close(original_fd)==0 && ::close(alternate_fd)==0);
    }
    assert(ingress.classify_raw_correction(first,corrections)==
           Classification::Classified);
    assert(ingress.last_durable_sequence()==12 &&
           ingress.last_classified_sequence()==12 &&
           ingress.ledger().size()==2);
    assert(ingress.classify_raw_correction(first,corrections)==
           Classification::Replay);
    fs::copy_file(wal,torn);
    fs::resize_file(torn,fs::file_size(torn)-4);
    fs::copy_file(wal,corrupt);
    {
      const int fd=::open(corrupt.c_str(),O_RDWR);
      assert(fd>=0);
      const auto at=static_cast<off_t>(fs::file_size(corrupt)-12);
      std::uint8_t value{};
      assert(::pread(fd,&value,1,at)==1);
      value^=1;
      assert(::pwrite(fd,&value,1,at)==1 && ::fsync(fd)==0);
      assert(::close(fd)==0);
    }
    fs::copy_file(wal,duplicate);
    {
      const int fd=::open(duplicate.c_str(),O_RDWR|O_APPEND);
      assert(fd>=0);
      std::uint8_t marker[75]{};
      assert(::pread(fd,marker,sizeof(marker),
          static_cast<off_t>(fs::file_size(wal)-sizeof(marker)))==
          static_cast<ssize_t>(sizeof(marker)));
      assert(::write(fd,marker,sizeof(marker))==
          static_cast<ssize_t>(sizeof(marker)));
      assert(::fsync(fd)==0 && ::close(fd)==0);
    }
    const auto replacement_path=dir/"replacement.gtc";
    fs::copy_file(gtc,replacement_path);
    execution::DurableCorrectionJournalV2 replacement(
        replacement_path,execution::CorrectionJournalOpenModeV2::RecoverExisting);
    assert(ingress.classify_raw_correction(first,replacement)==
           Classification::IdentityConflict);
    assert(ingress.commit_raw_correction(second).ack==
           execution::AckLevel::DurableCommitted);
    assert(corrections.commit(second)==
           execution::CorrectionStatusV2::DurableCommitted);
    assert(ingress.last_classified_sequence()==12);
  }
  {
    execution::ExecutionIngressJournal recovered(
        wal,stream,{},execution::IngressOpenMode::RecoverExisting);
    execution::DurableCorrectionJournalV2 corrections(
        gtc,execution::CorrectionJournalOpenModeV2::RecoverExisting);
    assert(recovered.healthy() && recovered.last_durable_sequence()==13 &&
           recovered.last_classified_sequence()==12);
    assert(recovered.classify_raw_correction(second,corrections)==
           Classification::Classified);
    assert(recovered.last_classified_sequence()==13);
    const auto first_visible=recovered.validated_correction_visibility_cut(first);
    const auto second_visible=recovered.validated_correction_visibility_cut(second);
    assert(first_visible && first_visible->sequence==12);
    assert(second_visible && second_visible->sequence==13);
    assert(first_visible->byte_size<second_visible->byte_size);
    assert(recovered.validates_complete_prefix_cut(*first_visible));
    const auto first_cut=recovered.validated_classification_cut(first);
    const auto latest=corrections.validated_durable_cut(first);
    assert(first_cut && latest && (*first_cut)[2]<(*latest)[2]);
    assert(corrections.validated_durable_cut(first,*first_cut)==first_cut);
    assert(recovered.classify_raw_correction(first,corrections)==
           Classification::Replay);
    assert(!corrections.validated_durable_cut(second,*first_cut));
    auto partial_frame=*first_cut;
    --partial_frame[2];
    assert(!corrections.validated_durable_cut(first,partial_frame));
    auto replaced_file=*first_cut;
    ++replaced_file[1];
    assert(!corrections.validated_durable_cut(first,replaced_file));
    assert(recovered.classify_raw_correction(second,corrections)==
           Classification::Replay);
    auto changed=second;
    changed.correction_id=999;
    assert(recovered.classify_raw_correction(changed,corrections)==
           Classification::IdentityConflict);
  }
  {
    execution::ExecutionIngressJournal recovered(
        torn,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(recovered.healthy() &&
           recovered.recovery_status()==
               execution::JournalRecoveryStatus::RecoveredTornTail &&
           recovered.last_durable_sequence()==12 &&
           recovered.last_classified_sequence()==10);
  }
  {
    const auto batch_wal=dir/"classification-batch.gtw";
    execution::ExecutionIngressJournal ingress(batch_wal,stream);
    execution::DurableCorrectionJournalV2 corrections(dir/"classification-batch.gtc");
    assert(ingress.append(report(1,10,500)).ack==
           execution::AckLevel::BusinessApplied);
    assert(ingress.commit_raw_correction(first).ack==
           execution::AckLevel::DurableCommitted);
    assert(ingress.append(report(3,12,501)).ack==
           execution::AckLevel::BusinessApplied);
    assert(ingress.commit_raw_correction(second).ack==
           execution::AckLevel::DurableCommitted);
    assert(corrections.commit(second)==
           execution::CorrectionStatusV2::DurableCommitted);
    assert(ingress.classify_raw_correction(second,corrections)==
           Classification::Classified);
    assert(!ingress.validated_correction_visibility_cut(second));
    assert(corrections.commit(first)==
           execution::CorrectionStatusV2::DurableCommitted);
    assert(ingress.classify_raw_correction(first,corrections)==
           Classification::Classified);
    const auto first_visible=ingress.validated_correction_visibility_cut(first);
    const auto second_visible=ingress.validated_correction_visibility_cut(second);
    assert(first_visible && second_visible && first_visible->sequence==13 &&
           second_visible->sequence==13 &&
           first_visible->byte_size==second_visible->byte_size &&
           first_visible->crc32==second_visible->crc32);
  }
  for (const auto& invalid:{corrupt,duplicate}) {
    execution::ExecutionIngressJournal rejected(
        invalid,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(!rejected.healthy() &&
           rejected.recovery_status()==
               execution::JournalRecoveryStatus::CorruptJournal);
  }
  {
    const auto uncertain=dir/"uncertain.gtw";
    bool fail=false;
    execution::ExecutionIngressJournal ingress(uncertain,stream,[&](int) {
      return fail ? -1 : 0;
    });
    execution::DurableCorrectionJournalV2 corrections(
        gtc,execution::CorrectionJournalOpenModeV2::RecoverExisting);
    assert(ingress.append(report(1,10,500)).ack==
           execution::AckLevel::BusinessApplied);
    assert(ingress.commit_raw_correction(first).ack==
           execution::AckLevel::DurableCommitted);
    assert(ingress.append(report(3,12,501)).ack==
           execution::AckLevel::BusinessApplied);
    fail=true;
    assert(ingress.classify_raw_correction(first,corrections)==
           Classification::IoError);
    assert(!ingress.healthy());
  }
  {
    const auto uncertain=dir/"uncertain.gtw";
    execution::ExecutionIngressJournal blocked(
        uncertain,stream,[](int) { return -1; },
        execution::IngressOpenMode::RecoverExisting);
    assert(!blocked.healthy());
    assert(blocked.recovery_status()==execution::JournalRecoveryStatus::IoError);
  }
  {
    const auto uncertain=dir/"uncertain.gtw";
    execution::ExecutionIngressJournal recovered(
        uncertain,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(recovered.healthy() && recovered.last_durable_sequence()==12 &&
           recovered.last_classified_sequence()==12);
  }
  {
    const auto uncertain_wal=dir/"uncertain-gtc.gtw";
    const auto uncertain_gtc=dir/"uncertain-gtc.gtc";
    execution::ExecutionIngressJournal ingress(uncertain_wal,stream);
    execution::DurableCorrectionJournalV2 corrections(uncertain_gtc);
    assert(ingress.append(report(1,10,500)).ack==
           execution::AckLevel::BusinessApplied);
    assert(ingress.commit_raw_correction(first).ack==
           execution::AckLevel::DurableCommitted);
    assert(ingress.append(report(3,12,501)).ack==
           execution::AckLevel::BusinessApplied);
    struct stat info{};
    assert(::stat(uncertain_gtc.c_str(),&info)==0);
    gtc_device=info.st_dev; gtc_inode=info.st_ino;
    fail_gtc_sync=true;
    assert(corrections.commit(first)==execution::CorrectionStatusV2::IoError);
    fail_gtc_sync=false;
    assert(!corrections.healthy());
  }
  {
    const auto uncertain_wal=dir/"uncertain-gtc.gtw";
    const auto uncertain_gtc=dir/"uncertain-gtc.gtc";
    execution::ExecutionIngressJournal ingress(
        uncertain_wal,stream,{},execution::IngressOpenMode::RecoverExisting);
    execution::DurableCorrectionJournalV2 corrections(
        uncertain_gtc,execution::CorrectionJournalOpenModeV2::RecoverExisting);
    assert(ingress.healthy() && corrections.healthy() &&
           corrections.records().size()==1);
    fail_gtc_sync=true;
    assert(ingress.classify_raw_correction(first,corrections)==
           Classification::EvidenceUnavailable);
    fail_gtc_sync=false;
    assert(ingress.healthy() && ingress.last_classified_sequence()==10);
    assert(ingress.classify_raw_correction(first,corrections)==
           Classification::Classified);
    assert(ingress.last_classified_sequence()==12);
    count_gtc_sync=true;
    assert(ingress.classify_raw_correction(first,corrections)==
           Classification::Replay);
    count_gtc_sync=false;
    assert(gtc_sync_count.exchange(0)==1);
    fail_gtc_sync=true;
    assert(ingress.classify_raw_correction(first,corrections)==
           Classification::EvidenceUnavailable);
    fail_gtc_sync=false;
    assert(ingress.classify_raw_correction(first,corrections)==
           Classification::Replay);
  }
  for (int variant=0;variant<3;++variant) {
    const bool mutate_logical=variant==2;
    const bool mutate_late=variant==1;
    const auto suffix=std::to_string(variant);
    const auto race_wal=dir/("race-"+suffix+".gtw");
    const auto race_gtc=dir/("race-"+suffix+".gtc");
    bool armed=false;
    std::uint8_t saved{};
    off_t changed_at{};
    const auto changed_path=mutate_logical ? race_gtc : race_wal;
    {
      execution::ExecutionIngressJournal ingress(race_wal,stream,[&](int) {
        if (!armed) return 0;
        armed=false;
        const int fd=::open(changed_path.c_str(),O_RDWR);
        changed_at=mutate_late ?
            static_cast<off_t>(fs::file_size(race_wal)-75-20) : 20;
        assert(fd>=0 && ::pread(fd,&saved,1,changed_at)==1);
        const std::uint8_t changed=saved^1;
        assert(::pwrite(fd,&changed,1,changed_at)==1 && ::fsync(fd)==0);
        assert(::close(fd)==0);
        return 0;
      });
      execution::DurableCorrectionJournalV2 corrections(race_gtc);
      assert(ingress.append(report(1,10,500)).ack==
             execution::AckLevel::BusinessApplied);
      assert(ingress.commit_raw_correction(first).ack==
             execution::AckLevel::DurableCommitted);
      assert(ingress.append(report(3,12,501)).ack==
             execution::AckLevel::BusinessApplied);
      assert(corrections.commit(first)==
             execution::CorrectionStatusV2::DurableCommitted);
      armed=true;
      assert(ingress.classify_raw_correction(first,corrections)==
             Classification::IoError);
      assert(!ingress.healthy());
    }
    const int fd=::open(changed_path.c_str(),O_RDWR);
    assert(fd>=0 && ::pwrite(fd,&saved,1,changed_at)==1 && ::fsync(fd)==0);
    assert(::close(fd)==0);
    execution::ExecutionIngressJournal recovered(
        race_wal,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(recovered.healthy() && recovered.last_classified_sequence()==12);
  }
  for (int variant=0;variant<3;++variant) {
    const auto source=dir/("append-swap-"+std::to_string(variant)+".gtw");
    const auto alternate_path=dir/("append-alternate-"+
                                   std::to_string(variant)+".gtw");
    const contracts::ExternalCancelConfirmedV1 cancel{
        {5,1,7,90,10,800,700,1},3,10,20,30,7,99,1,40,4001,
        contracts::Side::Buy,2};
    std::vector<std::uint8_t> replacement;
    {
      execution::ExecutionIngressJournal alternate(alternate_path,stream);
      if (variant==1)
        assert(alternate.append(report(1,10,500)).ack==
               execution::AckLevel::BusinessApplied);
      const auto start=fs::file_size(alternate_path);
      if (variant==0)
        assert(alternate.append(report(1,10,777)).ack==
               execution::AckLevel::BusinessApplied);
      if (variant==1) {
        auto changed=first;
        changed.correction_id=999;
        assert(alternate.commit_raw_correction(changed).ack==
               execution::AckLevel::DurableCommitted);
      }
      if (variant==2) {
        auto changed=cancel;
        changed.cancelled_lots=1;
        assert(alternate.append_cancel_confirmed(changed).ack==
               execution::AckLevel::BusinessApplied);
      }
      const int fd=::open(alternate_path.c_str(),O_RDONLY);
      assert(fd>=0);
      replacement.resize(fs::file_size(alternate_path)-start);
      assert(::pread(fd,replacement.data(),replacement.size(),start)==
             static_cast<ssize_t>(replacement.size()));
      assert(::close(fd)==0);
    }
    bool armed=false;
    execution::ExecutionIngressJournal ingress(source,stream,[&](int fd) {
      if (!armed) return 0;
      armed=false;
      const auto at=static_cast<off_t>(fs::file_size(source)-
                                       replacement.size());
      assert(::pwrite(fd,replacement.data(),replacement.size(),at)==
             static_cast<ssize_t>(replacement.size()));
      return 0;
    });
    if (variant==1)
      assert(ingress.append(report(1,10,500)).ack==
             execution::AckLevel::BusinessApplied);
    armed=true;
    if (variant==0)
      assert(ingress.append(report(1,10,500)).status==
             execution::IngressAppendStatus::IoError);
    if (variant==1)
      assert(ingress.commit_raw_correction(first).status==
             execution::IngressAppendStatus::IoError);
    if (variant==2)
      assert(ingress.append_cancel_confirmed(cancel).status==
             execution::IngressAppendStatus::IoError);
    assert(!ingress.healthy());
  }
  fs::remove_all(dir);
}

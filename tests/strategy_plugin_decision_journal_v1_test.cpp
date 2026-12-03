#include <gtrader/strategy_sim/durable_plugin_decision_v1.hpp>
#include <gtrader/strategy_sim/durable_rollout_approval_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <span>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace gtrader::strategy_sim;
namespace fs=std::filesystem;

int main() {
  char pattern[]="/tmp/gtrader-plugin-decision-XXXXXX";
  assert(::mkdtemp(pattern));
  const auto dir=fs::canonical(pattern);
  const auto qd_path=dir/"baseline.gqd";
  std::array<std::uint8_t,276> qd_header{};
  auto put=[&](std::size_t at,std::uint64_t value,int width) {
    for (int index=width-1;index>=0;--index)
      qd_header[at+static_cast<std::size_t>(width-1-index)]=
          static_cast<std::uint8_t>(value>>(index*8));
  };
  qd_header[0]='G'; qd_header[1]='Q'; qd_header[2]='D'; qd_header[3]='1';
  put(4,276,4); put(8,1,2); put(10,3,2);
  put(12,1,8); put(20,20,8); put(28,3,8); put(36,7,8);
  put(44,10,8); put(52,300,8);
  put(60,7,8); put(68,99,8);
  put(76,1,8); put(84,104,8); put(92,2,8); put(100,994,8);
  put(268,gtrader::runtime::journal_crc32_v1(
      std::span<const std::uint8_t>(qd_header.data(),268)),4);
  put(272,gtrader::runtime::kJournalCommitMarkerV1,4);
  auto decision=qd_header;
  std::fill(decision.begin()+12,decision.begin()+268,0);
  auto put_decision=[&](std::size_t at,std::uint64_t value,int width) {
    for (int index=width-1;index>=0;--index)
      decision[at+static_cast<std::size_t>(width-1-index)]=
          static_cast<std::uint8_t>(value>>(index*8));
  };
  put_decision(10,2,2); put_decision(12,1,8);
  put_decision(20,1,8); put_decision(28,20,8);
  put_decision(36,3,8); put_decision(44,7,8);
  put_decision(52,9,8); put_decision(60,7,8);
  put_decision(68,99,8); put_decision(148,107,8);
  const auto qd_crc=gtrader::runtime::journal_crc32_v1(
      std::span<const std::uint8_t>(decision.data(),268));
  put_decision(268,qd_crc,4);
  auto no_signal_decision=decision;
  auto put_no_signal=[&](std::size_t at,std::uint64_t value,int width) {
    for (int index=width-1;index>=0;--index)
      no_signal_decision[at+static_cast<std::size_t>(width-1-index)]=
          static_cast<std::uint8_t>(value>>(index*8));
  };
  put_no_signal(12,2,8); put_no_signal(52,11,8);
  put_no_signal(148,108,8);
  const auto no_signal_crc=gtrader::runtime::journal_crc32_v1(
      std::span<const std::uint8_t>(no_signal_decision.data(),268));
  put_no_signal(268,no_signal_crc,4);
  const int qd=::open(qd_path.c_str(),O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC,0600);
  assert(qd>=0 && ::write(qd,qd_header.data(),qd_header.size())==
      static_cast<ssize_t>(qd_header.size()) &&
      ::write(qd,decision.data(),decision.size())==
      static_cast<ssize_t>(decision.size()) &&
      ::write(qd,no_signal_decision.data(),no_signal_decision.size())==
      static_cast<ssize_t>(no_signal_decision.size()) && ::fsync(qd)==0);
  struct stat qd_info{};
  assert(::fstat(qd,&qd_info)==0 && ::close(qd)==0);
  put(172,static_cast<std::uint64_t>(qd_info.st_dev),8);
  put(180,static_cast<std::uint64_t>(qd_info.st_ino),8);
  put(268,gtrader::runtime::journal_crc32_v1(
      std::span<const std::uint8_t>(qd_header.data(),268)),4);
  const int qd_update=::open(qd_path.c_str(),O_RDWR|O_CLOEXEC);
  assert(qd_update>=0 && ::pwrite(qd_update,qd_header.data(),qd_header.size(),0)==
      static_cast<ssize_t>(qd_header.size()) && ::fsync(qd_update)==0 &&
      ::close(qd_update)==0);

  const RolloutScopeV1 scope{1,20,3,7,7,99};
  ArtifactSha256V1 artifact{};
  artifact.fill(0x5a);
  std::optional<RolloutConfirmationCutV1> approval;
  {
    DurableRolloutPolicyV1 policy(dir/"policy.gpr",scope,
        RolloutLedgerOpenModeV1::CreateNew);
    const RolloutStageV1 stages[]{RolloutStageV1::Shadow,
        RolloutStageV1::OfflineCanaryVetoOnly,
        RolloutStageV1::OfflinePromoted};
    for (std::uint64_t generation=1;generation<=3;++generation) {
      assert(policy.append({generation,2*generation+1,stages[generation-1],
          {3,15,2},artifact}));
      approval=policy.confirmation_cut();
      assert(approval && policy.attach_confirmed_cut(*approval));
    }
  }
  const auto approval_path=dir/"promotion.gpa";
  assert(DurableRolloutApprovalV1::publish(approval_path,*approval));
  const PluginDecisionBindingV1 binding{scope,qd_path,
      static_cast<std::uint64_t>(qd_info.st_dev),
      static_cast<std::uint64_t>(qd_info.st_ino),qd_header,approval_path,
      *approval,artifact};
  const auto journal_path=dir/"plugin.gqp";
  const gtrader::contracts::ExecutionIntentV1 intent{1003,1,10,300,7,99,
      gtrader::contracts::Side::Buy,104,2,0};
  const PluginDecisionOutcomeV1 outcome{1,qd_crc,9,107,3,true,intent};
  const PluginDecisionOutcomeV1 no_signal{2,no_signal_crc,11,108,3,false,{}};
  std::optional<TrustedPromotedDecisionReceiptV1> live_receipt;
  {
    DurablePluginDecisionV1 journal(journal_path,binding,
        PluginDecisionOpenModeV1::CreateNew);
    assert(journal.status()==PluginDecisionStatusV1::Ready);
    assert(journal.append(outcome)==PluginDecisionAppendV1::Applied);
    live_receipt=journal.mint_candidate_receipt(1,1024*1024);
    assert(live_receipt && live_receipt->matches_candidate(1,intent));
    assert(live_receipt->fingerprint()!=0 &&
        live_receipt->fingerprint()==
            journal.mint_candidate_receipt(1,1024*1024)->fingerprint());
    const auto verified=DurablePluginDecisionV1::read_candidate_prefix(
        journal_path,binding,*live_receipt);
    assert(verified && verified->qd_index==1 && verified->intent &&
        verified->intent->intent_id==1003);
    assert(!journal.mint_candidate_receipt(1,live_receipt->prefix_size()-1));
    const int tamper=::open(journal_path.c_str(),O_RDWR|O_CLOEXEC);
    const unsigned char corrupt=0x55;
    const unsigned char original=0x54;
    const auto last=static_cast<off_t>(live_receipt->prefix_size()-1);
    assert(tamper>=0 && ::pwrite(tamper,&corrupt,1,last)==1 &&
        ::fsync(tamper)==0);
    assert(!DurablePluginDecisionV1::read_candidate_prefix(
        journal_path,binding,*live_receipt));
    assert(::pwrite(tamper,&original,1,last)==1 && ::fsync(tamper)==0 &&
        ::close(tamper)==0);
    assert(DurablePluginDecisionV1::read_candidate_prefix(
        journal_path,binding,*live_receipt));
    const auto alternate=dir/"alternate.gqp";
    const auto original_path=dir/"original.gqp";
    fs::copy_file(journal_path,alternate);
    fs::rename(journal_path,original_path);
    fs::rename(alternate,journal_path);
    assert(!DurablePluginDecisionV1::read_candidate_prefix(
        journal_path,binding,*live_receipt));
    fs::remove(journal_path);
    fs::rename(original_path,journal_path);
    assert(DurablePluginDecisionV1::read_candidate_prefix(
        journal_path,binding,*live_receipt));
    const int qd_tamper=::open(qd_path.c_str(),O_RDWR|O_CLOEXEC);
    const unsigned char wrong_quote=0xff;
    assert(qd_tamper>=0 && ::pwrite(qd_tamper,&wrong_quote,1,276+52)==1 &&
        ::fsync(qd_tamper)==0);
    assert(!DurablePluginDecisionV1::read_candidate_prefix(
        journal_path,binding,*live_receipt));
    assert(::pwrite(qd_tamper,decision.data()+52,1,276+52)==1 &&
        ::fsync(qd_tamper)==0 && ::close(qd_tamper)==0);
    assert(DurablePluginDecisionV1::read_candidate_prefix(
        journal_path,binding,*live_receipt));
    assert(journal.append(no_signal)==PluginDecisionAppendV1::Applied);
    assert(journal.append(outcome)==PluginDecisionAppendV1::Replay);
    auto changed=outcome;
    changed.signal=false;
    changed.intent.reset();
    assert(journal.append(changed)==PluginDecisionAppendV1::Conflict);
    changed=outcome;
    changed.intent->book_id=301;
    assert(journal.append(changed)==PluginDecisionAppendV1::Unavailable);
    const auto saved=journal.record(1);
    assert(saved && saved->signal && saved->intent &&
           saved->intent->intent_id==1003);
    const auto saved_no_signal=journal.record(2);
    assert(saved_no_signal && !saved_no_signal->signal &&
           !saved_no_signal->intent);
    const int fault=::open(journal_path.c_str(),O_RDWR|O_CLOEXEC);
    const auto tail=static_cast<off_t>(fs::file_size(journal_path)-1);
    assert(fault>=0 && ::pwrite(fault,&corrupt,1,tail)==1 &&
        ::fsync(fault)==0);
    assert(journal.append(outcome)==PluginDecisionAppendV1::Unavailable &&
        !live_receipt->matches_candidate(1,intent));
    assert(::pwrite(fault,&original,1,tail)==1 && ::fsync(fault)==0 &&
        ::close(fault)==0);
  }
  assert(live_receipt && !live_receipt->matches_candidate(1,intent) &&
      !DurablePluginDecisionV1::read_candidate_prefix(
          journal_path,binding,*live_receipt));
  std::optional<RecoveredPluginDecisionHistoryProofV1> recovered_proof;
  {
    DurablePluginDecisionV1 recovered(journal_path,binding,
        PluginDecisionOpenModeV1::RecoverExisting);
    assert(recovered.status()==PluginDecisionStatusV1::Ready);
    const auto prefix_size=fs::file_size(journal_path);
    assert(!recovered.recovered_history_proof(prefix_size-1));
    recovered_proof=recovered.recovered_history_proof(prefix_size);
    assert(recovered_proof && recovered_proof->prefix_size()==prefix_size);
    const auto view=DurablePluginDecisionV1::read_recovered_history_prefix(
        journal_path,binding,*recovered_proof);
    assert(view && view->path()==journal_path && view->device() &&
           view->inode() && view->binding()==binding);
    assert(view && view->outcome(1) && view->outcome(1)->signal &&
           view->outcome(2) && !view->outcome(2)->signal &&
           !view->outcome(3) && view->fingerprint(1) &&
           *view->fingerprint(1)==live_receipt->fingerprint() &&
           view->fingerprint(2) && *view->fingerprint(2) &&
           !view->fingerprint(3));
    const auto displaced=dir/"recovery-original.gqp";
    const auto replacement=dir/"recovery-replacement.gqp";
    fs::copy_file(journal_path,replacement);
    fs::rename(journal_path,displaced);
    fs::rename(replacement,journal_path);
    assert(!DurablePluginDecisionV1::read_recovered_history_prefix(
        journal_path,binding,*recovered_proof));
    fs::remove(journal_path);
    fs::rename(displaced,journal_path);
    assert(DurablePluginDecisionV1::read_recovered_history_prefix(
        journal_path,binding,*recovered_proof));
    const auto saved=recovered.record(1);
    assert(saved && saved->quote_sequence==9 && saved->qd_frame_crc==qd_crc);
    assert(recovered.append(outcome)==PluginDecisionAppendV1::Replay);
    assert(recovered.append(no_signal)==PluginDecisionAppendV1::Replay);
    assert(!recovered.mint_candidate_receipt(1,1024*1024));
  }
  assert(recovered_proof &&
      !DurablePluginDecisionV1::read_recovered_history_prefix(
          journal_path,binding,*recovered_proof));
  {
    auto wrong=binding;
    wrong.artifact[0]^=1;
    DurablePluginDecisionV1 rejected(journal_path,wrong,
        PluginDecisionOpenModeV1::RecoverExisting);
    assert(rejected.status()==PluginDecisionStatusV1::Corrupt);
  }
  {
    DurablePluginDecisionV1 active(journal_path,binding,
        PluginDecisionOpenModeV1::RecoverExisting);
    assert(active.status()==PluginDecisionStatusV1::Ready);
    auto wrong=outcome;
    wrong.qd_frame_crc^=1;
    assert(active.append(wrong)==PluginDecisionAppendV1::Unavailable);
    wrong=outcome;
    ++wrong.quote_sequence;
    assert(active.append(wrong)==PluginDecisionAppendV1::Unavailable);
  }
  {
    const int fd=::open(qd_path.c_str(),O_RDWR|O_CLOEXEC);
    const unsigned char changed=0xff;
    assert(fd>=0 && ::pwrite(fd,&changed,1,276+52)==1 && ::fsync(fd)==0);
    DurablePluginDecisionV1 rejected(journal_path,binding,
        PluginDecisionOpenModeV1::RecoverExisting);
    assert(rejected.status()==PluginDecisionStatusV1::Corrupt);
    assert(::pwrite(fd,decision.data()+52,1,276+52)==1 &&
        ::fsync(fd)==0 && ::close(fd)==0);
  }
  {
    DurablePluginDecisionV1 active(journal_path,binding,
        PluginDecisionOpenModeV1::RecoverExisting);
    assert(active.status()==PluginDecisionStatusV1::Ready);
    const int fd=::open(journal_path.c_str(),O_RDWR|O_CLOEXEC);
    const unsigned char changed=0x50;
    assert(fd>=0 && ::pwrite(fd,&changed,1,0)==1 && ::fsync(fd)==0 &&
        ::close(fd)==0);
    assert(!active.record(1));
    assert(active.append(outcome)==PluginDecisionAppendV1::Unavailable);
  }
  {
    DurablePluginDecisionV1 rejected(journal_path,binding,
        PluginDecisionOpenModeV1::RecoverExisting);
    assert(rejected.status()==PluginDecisionStatusV1::Corrupt);
  }
  {
    const int fd=::open(journal_path.c_str(),O_RDWR|O_CLOEXEC);
    const unsigned char restored=0x47;
    assert(fd>=0 && ::pwrite(fd,&restored,1,0)==1 && ::fsync(fd)==0 &&
        ::close(fd)==0);
  }
  {
    const auto replacement=dir/"replacement.gqd";
    const auto original=dir/"original.gqd";
    const int fd=::open(replacement.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    assert(fd>=0 && ::write(fd,qd_header.data(),qd_header.size())==
        static_cast<ssize_t>(qd_header.size()) && ::fsync(fd)==0 &&
        ::close(fd)==0);
    fs::rename(qd_path,original);
    fs::rename(replacement,qd_path);
    DurablePluginDecisionV1 rejected(journal_path,binding,
        PluginDecisionOpenModeV1::RecoverExisting);
    assert(rejected.status()==PluginDecisionStatusV1::Corrupt);
    fs::remove(qd_path);
    fs::rename(original,qd_path);
  }
  {
    const int fd=::open(journal_path.c_str(),O_WRONLY|O_APPEND|O_CLOEXEC);
    const unsigned char torn=0x47;
    assert(fd>=0 && ::write(fd,&torn,1)==1 && ::fsync(fd)==0 &&
        ::close(fd)==0);
    DurablePluginDecisionV1 rejected(journal_path,binding,
        PluginDecisionOpenModeV1::RecoverExisting);
    assert(rejected.status()==PluginDecisionStatusV1::Corrupt);
  }
  fs::remove_all(dir);
}

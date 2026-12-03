#include <gtrader/strategy_sim/durable_rollout_policy_v1.hpp>
#include <gtrader/strategy_sim/durable_rollout_approval_v1.hpp>
#include <gtrader/runtime/journal_replay_v1.hpp>

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

using namespace gtrader::strategy_sim;
namespace {
constexpr RolloutScopeV1 kScope{1,20,3,7,7,99};
constexpr RolloutCohortV1 kCohort{3,20,2};
constexpr auto Ready=RolloutLedgerStatusV1::Ready;
constexpr auto Shadow=RolloutStageV1::Shadow;
constexpr auto Canary=RolloutStageV1::OfflineCanaryVetoOnly;
constexpr auto Rollback=RolloutStageV1::BuiltinRollback;
constexpr auto Create=RolloutLedgerOpenModeV1::CreateNew;
constexpr auto Recover=RolloutLedgerOpenModeV1::RecoverExisting;

ArtifactSha256V1 artifact(std::uint8_t byte) {
  ArtifactSha256V1 result{};
  result.fill(byte);
  return result;
}
RolloutPolicyV1 policy(std::uint64_t generation,std::uint64_t effective,
    RolloutStageV1 stage,ArtifactSha256V1 digest=artifact(0x5a)) {
  return {generation,effective,stage,kCohort,digest};
}
RolloutConfirmationCutV1 confirm(DurableRolloutPolicyV1& ledger,
    std::uint64_t generation) {
  auto cut=ledger.confirmation_cut();
  assert(cut && cut->generation==generation &&
         ledger.attach_confirmed_cut(*cut));
  return std::move(*cut);
}
}

int main() {
  char pattern[]="/tmp/gtrader-rollout-ledger-XXXXXX";
  assert(::mkdtemp(pattern));
  const std::filesystem::path dir(pattern);
  const auto path=dir/"policy.gpr";
  std::optional<RolloutConfirmationCutV1> prior_cut,latest_cut;
  {
    DurableRolloutPolicyV1 relative("relative.gpr",kScope,Create);
    assert(relative.status()==RolloutLedgerStatusV1::Corrupt);
    assert(!std::filesystem::exists("relative.gpr"));
  }
  {
    DurableRolloutPolicyV1 ledger(path,kScope,Create);
    assert(ledger.status()==Ready);
    assert(ledger.policy_for(1)->stage==RolloutStageV1::Builtin);
    assert(ledger.append(policy(1,3,Shadow)));
    assert(ledger.status()==RolloutLedgerStatusV1::HistoryOnly);
    assert(ledger.policy_for(2)->stage==RolloutStageV1::Builtin);
    assert(!ledger.policy_for(3));
    confirm(ledger,1);
    assert(ledger.status()==Ready);
    assert(ledger.policy_for(2)->stage==RolloutStageV1::Builtin);
    assert(ledger.policy_for(3)->stage==Shadow);
    assert(cohort_selects(*ledger.policy_for(3),3));
    assert(!cohort_selects(*ledger.policy_for(4),4));
    assert(!ledger.append(policy(1,7,Canary)) && ledger.status()==Ready);
    assert(!ledger.append(policy(3,7,Canary)) && ledger.status()==Ready);
    assert(!ledger.append(policy(2,7,Canary,artifact(0x6b))) &&
           ledger.status()==Ready);
    assert(ledger.append(policy(2,7,Canary)));
    assert(ledger.policy_for(6)->stage==Shadow);
    assert(!ledger.policy_for(7));
    confirm(ledger,2);
    assert(ledger.policy_for(6)->stage==Shadow);
    assert(ledger.policy_for(7)->stage==Canary);
    assert(ledger.append(policy(3,9,Rollback)));
    prior_cut=confirm(ledger,3);
    assert(ledger.policy_for(8)->stage==Canary);
    assert(ledger.policy_for(9)->stage==Rollback);
    assert(!cohort_selects(*ledger.policy_for(9),9));
    assert(ledger.append(policy(4,11,Shadow,artifact(0x6b))));
    latest_cut=confirm(ledger,4);
    assert(DurableRolloutPolicyV1::verifies_cut(*latest_cut));
    assert(!DurableRolloutPolicyV1::verifies_cut(*prior_cut));
  }
  {
    DurableRolloutPolicyV1 no_witness(path,kScope,Recover);
    assert(no_witness.status()==RolloutLedgerStatusV1::HistoryOnly);
    assert(!no_witness.policy_for(12));
  }
  {
    DurableRolloutPolicyV1 stale(path,kScope,Recover,prior_cut);
    assert(stale.status()==RolloutLedgerStatusV1::Unacknowledged);
    assert(!stale.policy_for(12));
  }
  {
    DurableRolloutPolicyV1 wrong(path,{1,20,3,7,7,100},Recover,latest_cut);
    assert(wrong.status()==RolloutLedgerStatusV1::Corrupt);
  }
  {
    DurableRolloutPolicyV1 recovered(path,kScope,Recover,latest_cut);
    assert(recovered.status()==Ready);
    const RolloutStageV1 expected[]={
        RolloutStageV1::Builtin,RolloutStageV1::Builtin,Shadow,Shadow,
        Shadow,Shadow,Canary,Canary,Rollback,Rollback,Shadow,Shadow};
    for (std::uint64_t sequence=1;sequence<=12;++sequence)
      assert(recovered.policy_for(sequence)->stage==expected[sequence-1]);
  }
  {
    const auto short_path=dir/"full.gpr";
    DurableRolloutPolicyV1 full(short_path,kScope,Create,{},3);
    assert(full.status()==Ready);
    assert(full.append(policy(1,3,Shadow)));
    confirm(full,1);
    assert(!full.append(policy(2,7,Canary)));
    assert(full.status()==RolloutLedgerStatusV1::Capacity);
    assert(!full.policy_for(7));
  }
  {
    const auto unacked_path=dir/"unacked.gpr";
    int sync_calls=0;
    {
      DurableRolloutPolicyV1 ledger(unacked_path,kScope,Create,{},16,
          [&](int fd) { return ++sync_calls==2 ? -1 : ::fsync(fd); });
      assert(ledger.status()==Ready);
      assert(!ledger.append(policy(1,3,Shadow)));
      assert(ledger.status()==RolloutLedgerStatusV1::IoError);
      assert(!ledger.policy_for(3));
    }
    DurableRolloutPolicyV1 restarted(unacked_path,kScope,Recover);
    assert(restarted.status()==RolloutLedgerStatusV1::Corrupt);
  }
  {
    const auto ack_path=dir/"ack-uncertain.gpr";
    int sync_calls=0;
    std::optional<RolloutConfirmationCutV1> original_cut;
    {
      DurableRolloutPolicyV1 ledger(ack_path,kScope,Create,{},16,
          [&](int fd) { return ++sync_calls==3 ? -1 : ::fsync(fd); });
      assert(ledger.status()==Ready);
      original_cut=ledger.confirmation_cut();
      assert(original_cut && original_cut->generation==0);
      assert(!ledger.append(policy(1,3,Shadow)));
      assert(ledger.status()==RolloutLedgerStatusV1::IoError);
    }
    DurableRolloutPolicyV1 restarted(ack_path,kScope,Recover,original_cut);
    assert(restarted.status()==RolloutLedgerStatusV1::Unacknowledged);
    assert(!restarted.policy_for(3));
  }
  {
    const auto intended_path=dir/"intended.gpr";
    const auto alternate_path=dir/"alternate.gpr";
    std::optional<RolloutConfirmationCutV1> intended_cut;
    {
      DurableRolloutPolicyV1 intended(intended_path,kScope,Create);
      assert(intended.append(policy(1,3,Shadow)));
      intended_cut=confirm(intended,1);
      DurableRolloutPolicyV1 alternate(alternate_path,kScope,Create);
      assert(alternate.append(policy(1,3,Shadow,artifact(0x6b))));
      const auto alternate_cut=confirm(alternate,1);
      assert(alternate_cut.generation==intended_cut->generation &&
             alternate_cut.prefix!=intended_cut->prefix);
      assert(!alternate.attach_confirmed_cut(*intended_cut));
    }
    struct stat before{},after{};
    assert(::stat(intended_path.c_str(),&before)==0);
    std::ifstream alternate(alternate_path,std::ios::binary);
    std::ofstream intended(intended_path,std::ios::binary|std::ios::trunc);
    intended << alternate.rdbuf();
    intended.close();
    assert(intended && ::stat(intended_path.c_str(),&after)==0 &&
           before.st_dev==after.st_dev && before.st_ino==after.st_ino &&
           before.st_size==after.st_size);
    assert(!DurableRolloutPolicyV1::verifies_cut(*intended_cut));
    DurableRolloutPolicyV1 rebound(intended_path,kScope,Recover,intended_cut);
    assert(rebound.status()==RolloutLedgerStatusV1::Unacknowledged);
    assert(!rebound.policy_for(3));
  }
  {
    const auto replacement=dir/"same-policy.gpr";
    assert(std::filesystem::copy_file(path,replacement));
    auto proposed=*latest_cut;
    proposed.path=replacement;
    DurableRolloutPolicyV1 copied(replacement,kScope,Recover,proposed);
    assert(copied.status()==RolloutLedgerStatusV1::Unacknowledged);
    assert(!copied.policy_for(8));
  }
  {
    const auto corrupt_path=dir/"corrupt.gpr";
    std::filesystem::copy_file(path,corrupt_path);
    const int fd=::open(corrupt_path.c_str(),O_WRONLY|O_CLOEXEC);
    assert(fd>=0);
    const char changed='Z';
    const auto offset=static_cast<off_t>(std::filesystem::file_size(corrupt_path)-10);
    assert(::pwrite(fd,&changed,1,offset)==1 && ::fsync(fd)==0);
    ::close(fd);
    DurableRolloutPolicyV1 corrupt(corrupt_path,kScope,Recover,latest_cut);
    assert(corrupt.status()==RolloutLedgerStatusV1::Corrupt);
    assert(!corrupt.policy_for(12));
  }
  {
    const int fd=::open(path.c_str(),O_WRONLY|O_APPEND|O_CLOEXEC);
    assert(fd>=0);
    const char torn='x';
    assert(::write(fd,&torn,1)==1 && ::fsync(fd)==0);
    ::close(fd);
    DurableRolloutPolicyV1 torn_recovery(path,kScope,Recover,latest_cut);
    assert(torn_recovery.status()==RolloutLedgerStatusV1::Corrupt);
    assert(!torn_recovery.policy_for(12));
  }
  {
    const auto promoted_path=dir/"promoted.gpr";
    std::optional<RolloutConfirmationCutV1> promoted_cut;
    {
      DurableRolloutPolicyV1 promoted(promoted_path,kScope,Create);
      assert(promoted.status()==Ready);
      assert(promoted.append(policy(1,3,Shadow)));
      confirm(promoted,1);
      assert(!promoted.append(policy(2,7,RolloutStageV1::OfflinePromoted)));
      assert(promoted.append(policy(2,7,Canary)));
      confirm(promoted,2);
      assert(promoted.append(policy(3,9,RolloutStageV1::OfflinePromoted)));
      promoted_cut=confirm(promoted,3);
      assert(promoted.policy_for(9)->stage==RolloutStageV1::OfflinePromoted);
      assert(cohort_selects(*promoted.policy_for(9),9));
      assert(!cohort_selects(*promoted.policy_for(10),10));
      assert(promoted.append(policy(4,11,Rollback)));
      promoted_cut=confirm(promoted,4);
      assert(promoted.policy_for(11)->stage==Rollback);
    }
    assert(promoted_cut && DurableRolloutPolicyV1::verifies_cut(*promoted_cut));
    const auto approval_path=dir/"promoted.gpa";
    assert(DurableRolloutApprovalV1::publish(approval_path,*promoted_cut));
    assert(DurableRolloutApprovalV1::read(approval_path)==promoted_cut);
    DurableRolloutPolicyV1 restarted(promoted_path,kScope,Recover,promoted_cut);
    assert(restarted.status()==Ready);
    assert(restarted.policy_for(9)->stage==RolloutStageV1::OfflinePromoted);
    assert(restarted.policy_for(11)->stage==Rollback);
    const int fd=::open(promoted_path.c_str(),O_RDONLY|O_CLOEXEC);
    assert(fd>=0);
    const gtrader::runtime::JournalReplayLayoutV1 legacy{{'G','P','R','1'},8,12,
        116,[](std::uint16_t version,std::uint32_t size) noexcept {
          return version==1 && size==116 ?
              gtrader::runtime::JournalFrameStatusV1::Frame :
              gtrader::runtime::JournalFrameStatusV1::UnsupportedVersion;
        }};
    const auto old_reader=gtrader::runtime::read_journal_frame_v1(
        fd,5*116,promoted_cut->prefix.size(),legacy);
    assert(old_reader.status==
           gtrader::runtime::JournalFrameStatusV1::UnsupportedVersion);
    assert(::close(fd)==0);
  }
  std::filesystem::remove_all(dir);
}

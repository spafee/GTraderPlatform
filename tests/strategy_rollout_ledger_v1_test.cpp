#include <gtrader/strategy_sim/durable_rollout_policy_v1.hpp>

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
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
}

int main() {
  char pattern[]="/tmp/gtrader-rollout-ledger-XXXXXX";
  assert(::mkdtemp(pattern));
  const std::filesystem::path dir(pattern);
  const auto path=dir/"policy.gpr";
  {
    DurableRolloutPolicyV1 relative("relative.gpr",kScope,Create,0);
    assert(relative.status()==RolloutLedgerStatusV1::Corrupt);
    assert(!std::filesystem::exists("relative.gpr"));
  }
  {
    DurableRolloutPolicyV1 ledger(path,kScope,Create,0);
    assert(ledger.status()==Ready);
    assert(ledger.policy_for(1)->stage==RolloutStageV1::Builtin);
    assert(ledger.append(policy(1,3,Shadow)));
    assert(ledger.status()==RolloutLedgerStatusV1::HistoryOnly);
    assert(ledger.policy_for(2)->stage==RolloutStageV1::Builtin);
    assert(!ledger.policy_for(3));
    assert(ledger.attach_confirmed_generation(1) && ledger.status()==Ready);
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
    assert(ledger.attach_confirmed_generation(2));
    assert(ledger.policy_for(6)->stage==Shadow);
    assert(ledger.policy_for(7)->stage==Canary);
    assert(ledger.append(policy(3,9,Rollback)));
    assert(ledger.attach_confirmed_generation(3));
    assert(ledger.policy_for(8)->stage==Canary);
    assert(ledger.policy_for(9)->stage==Rollback);
    assert(!cohort_selects(*ledger.policy_for(9),9));
    assert(ledger.append(policy(4,11,Shadow,artifact(0x6b))));
    assert(ledger.attach_confirmed_generation(4));
  }
  {
    DurableRolloutPolicyV1 no_witness(path,kScope,Recover);
    assert(no_witness.status()==RolloutLedgerStatusV1::HistoryOnly);
    assert(!no_witness.policy_for(12));
  }
  {
    DurableRolloutPolicyV1 stale(path,kScope,Recover,3);
    assert(stale.status()==RolloutLedgerStatusV1::Unacknowledged);
    assert(!stale.policy_for(12));
  }
  {
    DurableRolloutPolicyV1 wrong(path,{1,20,3,7,7,100},Recover,4);
    assert(wrong.status()==RolloutLedgerStatusV1::Corrupt);
  }
  {
    DurableRolloutPolicyV1 recovered(path,kScope,Recover,4);
    assert(recovered.status()==Ready);
    const RolloutStageV1 expected[]={
        RolloutStageV1::Builtin,RolloutStageV1::Builtin,Shadow,Shadow,
        Shadow,Shadow,Canary,Canary,Rollback,Rollback,Shadow,Shadow};
    for (std::uint64_t sequence=1;sequence<=12;++sequence)
      assert(recovered.policy_for(sequence)->stage==expected[sequence-1]);
  }
  {
    const auto short_path=dir/"full.gpr";
    DurableRolloutPolicyV1 full(short_path,kScope,Create,0,3);
    assert(full.status()==Ready);
    assert(full.append(policy(1,3,Shadow)));
    assert(full.attach_confirmed_generation(1));
    assert(!full.append(policy(2,7,Canary)));
    assert(full.status()==RolloutLedgerStatusV1::Capacity);
    assert(!full.policy_for(7));
  }
  {
    const auto unacked_path=dir/"unacked.gpr";
    int sync_calls=0;
    {
      DurableRolloutPolicyV1 ledger(unacked_path,kScope,Create,0,16,
          [&](int fd) { return ++sync_calls==2 ? -1 : ::fsync(fd); });
      assert(ledger.status()==Ready);
      assert(!ledger.append(policy(1,3,Shadow)));
      assert(ledger.status()==RolloutLedgerStatusV1::IoError);
      assert(!ledger.policy_for(3));
    }
    DurableRolloutPolicyV1 restarted(unacked_path,kScope,Recover,0);
    assert(restarted.status()==RolloutLedgerStatusV1::Corrupt);
  }
  {
    const auto ack_path=dir/"ack-uncertain.gpr";
    int sync_calls=0;
    {
      DurableRolloutPolicyV1 ledger(ack_path,kScope,Create,0,16,
          [&](int fd) { return ++sync_calls==3 ? -1 : ::fsync(fd); });
      assert(ledger.status()==Ready);
      assert(!ledger.append(policy(1,3,Shadow)));
      assert(ledger.status()==RolloutLedgerStatusV1::IoError);
    }
    DurableRolloutPolicyV1 restarted(ack_path,kScope,Recover,0);
    assert(restarted.status()==RolloutLedgerStatusV1::Unacknowledged);
    assert(!restarted.policy_for(3));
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
    DurableRolloutPolicyV1 corrupt(corrupt_path,kScope,Recover,4);
    assert(corrupt.status()==RolloutLedgerStatusV1::Corrupt);
    assert(!corrupt.policy_for(12));
  }
  {
    const int fd=::open(path.c_str(),O_WRONLY|O_APPEND|O_CLOEXEC);
    assert(fd>=0);
    const char torn='x';
    assert(::write(fd,&torn,1)==1 && ::fsync(fd)==0);
    ::close(fd);
    DurableRolloutPolicyV1 torn_recovery(path,kScope,Recover,4);
    assert(torn_recovery.status()==RolloutLedgerStatusV1::Corrupt);
    assert(!torn_recovery.policy_for(12));
  }
  std::filesystem::remove_all(dir);
}

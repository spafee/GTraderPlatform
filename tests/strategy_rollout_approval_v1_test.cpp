#include <gtrader/strategy_sim/durable_rollout_approval_v1.hpp>
#include <gtrader/strategy_sim/durable_rollout_policy_v1.hpp>

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace gtrader::strategy_sim;

int main() {
  char pattern[]="/tmp/gtrader-rollout-approval-XXXXXX";
  assert(::mkdtemp(pattern));
  const std::filesystem::path dir(pattern);
  const auto ledger_path=dir/"policy.gpr";
  const auto approval_path=dir/"approved.gpa";
  RolloutConfirmationCutV1 expected;
  {
    const RolloutScopeV1 scope{1,20,3,7,7,99};
    ArtifactSha256V1 artifact{};
    artifact.fill(0x5a);
    DurableRolloutPolicyV1 ledger(ledger_path,scope,
        RolloutLedgerOpenModeV1::CreateNew);
    assert(ledger.status()==RolloutLedgerStatusV1::Ready);
    const RolloutPolicyV1 policy{
        1,3,RolloutStageV1::Shadow,{3,20,2},artifact};
    assert(ledger.append(policy));
    auto cut=ledger.confirmation_cut();
    assert(cut);
    expected=*cut;
    assert(DurableRolloutApprovalV1::publish(approval_path,*cut));
    assert(!DurableRolloutApprovalV1::publish(approval_path,*cut));
    const auto approved=DurableRolloutApprovalV1::read(approval_path);
    assert(approved && approved->path==cut->path &&
           approved->device==cut->device && approved->inode==cut->inode &&
           approved->generation==cut->generation &&
           approved->prefix==cut->prefix);
    assert(ledger.attach_confirmed_cut(*approved));
    assert(ledger.policy_for(3)->stage==RolloutStageV1::Shadow);
  }
  {
    const auto approved=DurableRolloutApprovalV1::read(approval_path);
    DurableRolloutPolicyV1 recovered(ledger_path,{1,20,3,7,7,99},
        RolloutLedgerOpenModeV1::RecoverExisting,approved);
    assert(recovered.status()==RolloutLedgerStatusV1::Ready);
    assert(recovered.policy_for(3)->stage==RolloutStageV1::Shadow);
  }
  {
    auto wrong=expected;
    wrong.inode+=1;
    const auto path=dir/"wrong-inode.gpa";
    assert(!DurableRolloutApprovalV1::publish(path,wrong));
    assert(!std::filesystem::exists(path));
    wrong=expected;
    wrong.device+=1;
    const auto device_path=dir/"wrong-device.gpa";
    assert(!DurableRolloutApprovalV1::publish(device_path,wrong));
    assert(!std::filesystem::exists(device_path));
    wrong=expected;
    wrong.generation+=1;
    const auto generation_path=dir/"wrong-generation.gpa";
    assert(!DurableRolloutApprovalV1::publish(generation_path,wrong));
    assert(!std::filesystem::exists(generation_path));
    wrong=expected;
    wrong.prefix[12]^=1;
    const auto prefix_path=dir/"wrong-prefix.gpa";
    assert(!DurableRolloutApprovalV1::publish(prefix_path,wrong));
    assert(!std::filesystem::exists(prefix_path));
    wrong=expected;
    wrong.path=dir/"other-policy.gpr";
    const auto ledger_mismatch=dir/"wrong-ledger.gpa";
    assert(!DurableRolloutApprovalV1::publish(ledger_mismatch,wrong));
    assert(!std::filesystem::exists(ledger_mismatch));
    assert(!DurableRolloutApprovalV1::publish("relative-approval.gpa",expected));
  }
  {
    const auto corrupt=dir/"corrupt.gpa";
    assert(std::filesystem::copy_file(approval_path,corrupt));
    assert(::chmod(corrupt.c_str(),0600)==0);
    const int fd=::open(corrupt.c_str(),O_RDWR|O_CLOEXEC);
    assert(fd>=0);
    unsigned char byte{};
    assert(::pread(fd,&byte,1,20)==1);
    byte^=1;
    assert(::pwrite(fd,&byte,1,20)==1 && ::fsync(fd)==0);
    ::close(fd);
    assert(::chmod(corrupt.c_str(),0400)==0);
    assert(!DurableRolloutApprovalV1::read(corrupt));
  }
  {
    const auto torn=dir/"torn.gpa";
    assert(std::filesystem::copy_file(approval_path,torn));
    assert(::chmod(torn.c_str(),0600)==0);
    assert(::truncate(torn.c_str(),7)==0);
    assert(::chmod(torn.c_str(),0400)==0);
    assert(!DurableRolloutApprovalV1::read(torn));
    const auto link=dir/"linked.gpa";
    std::filesystem::create_symlink(approval_path,link);
    assert(!DurableRolloutApprovalV1::read(link));
    const auto pipe=dir/"pipe.gpa";
    assert(::mkfifo(pipe.c_str(),0600)==0);
    assert(!DurableRolloutApprovalV1::read(pipe));
    const auto writable=dir/"writable.gpa";
    assert(std::filesystem::copy_file(approval_path,writable));
    assert(::chmod(writable.c_str(),0600)==0);
    assert(!DurableRolloutApprovalV1::read(writable));
  }
  {
    const int fd=::open(ledger_path.c_str(),O_RDWR|O_CLOEXEC);
    assert(fd>=0);
    unsigned char changed{};
    assert(::pread(fd,&changed,1,20)==1);
    changed^=1;
    assert(::pwrite(fd,&changed,1,20)==1 && ::fsync(fd)==0);
    ::close(fd);
    assert(!DurableRolloutApprovalV1::read(approval_path));
  }
  std::filesystem::remove_all(dir);
}

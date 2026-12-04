#include <gtrader/runtime/approved_plugin_session_v1.hpp>
#include <gtrader/runtime/plugin_sha256_v1.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <grp.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {
namespace fs=std::filesystem;
using namespace gtrader::runtime;

std::array<std::uint8_t,32> digest(const fs::path& path) {
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  std::array<std::uint8_t,32> value{};
  const bool okay=fd>=0 && plugin_sha256_fd_v1(fd,value);
  if (fd>=0) ::close(fd);
  if (!okay) throw 1;
  return value;
}

bool publish_chain(const fs::path& dir,const fs::path& helper,
    const fs::path& module) {
  PluginApprovalRecordV1 first{};
  auto& m=first.manifest;
  m.generation=1;
  m.effective_sequence=100;
  m.capability={0x51554f54455f5631ULL,0x5349474e414c5f31ULL};
  m.abi_version=GTRADER_PLUGIN_ABI_V1;
  m.input_schema_version=1;
  m.output_schema_version=1;
  m.input_bytes=2;
  m.output_bytes=1;
  m.scope_digest[0]=1;
  m.configuration_digest[0]=4;
  m.module_digest=digest(module);
  m.helper_digest=digest(helper);
  m.first_sequence=100;
  m.last_sequence=300;
  m.every_nth=2;
  const auto one=dir/"one.gpa2";
  const auto two=dir/"two.gpa2";
  const auto three=dir/"three.gpa2";
  if (!DurablePluginApprovalV1::publish(one,first,{})) return false;
  const std::vector<fs::path> first_chain{one};
  auto second=first;
  second.manifest.generation=2;
  second.manifest.effective_sequence=120;
  second.manifest.stage=PluginRolloutStageV1::CanaryVetoOnly;
  const auto tip1=DurablePluginApprovalV1::recover(
      first_chain,m.scope_digest,m.capability);
  if (!tip1) return false;
  second.prior_approval_digest=tip1->approval_digest;
  if (!DurablePluginApprovalV1::publish(two,second,first_chain)) return false;
  const std::vector<fs::path> second_chain{one,two};
  auto third=second;
  third.manifest.generation=3;
  third.manifest.effective_sequence=140;
  third.manifest.stage=PluginRolloutStageV1::PromotionCandidate;
  const auto tip2=DurablePluginApprovalV1::recover(
      second_chain,m.scope_digest,m.capability);
  if (!tip2) return false;
  third.prior_approval_digest=tip2->approval_digest;
  return DurablePluginApprovalV1::publish(three,third,second_chain) &&
      ::chmod(one.c_str(),0444)==0 && ::chmod(two.c_str(),0444)==0 &&
      ::chmod(three.c_str(),0444)==0;
}

bool evaluate_as(uid_t user,gid_t group,const fs::path& dir,
    const fs::path& helper,const fs::path& module) {
  if (::setgroups(0,nullptr)!=0 || ::setgid(group)!=0 ||
      ::setuid(user)!=0 || ::geteuid()!=user ||
      user==0) return false;
  const std::vector<fs::path> chain{
      dir/"one.gpa2",dir/"two.gpa2",dir/"three.gpa2"};
  PluginApprovalExpectationV1 expected{};
  expected.scope_digest[0]=1;
  expected.configuration_digest[0]=4;
  expected.capability={0x51554f54455f5631ULL,0x5349474e414c5f31ULL};
  expected.input_schema_version=1;
  expected.output_schema_version=1;
  expected.input_bytes=2;
  expected.output_bytes=1;
  auto session=ApprovedPluginSessionV1::load(module,helper,chain,expected);
  if (!session ||
      session->manifest().stage!=PluginRolloutStageV1::PromotionCandidate)
    return false;
  const std::array<std::uint8_t,2> input{1,2};
  const auto evidence=session->evaluate_with_evidence(
      140,input,std::chrono::seconds(5));
  const auto approval=DurablePluginApprovalV1::recover(
      chain,expected.scope_digest,expected.capability);
  return evidence && approval && evidence->approval==*approval &&
      evidence->source_sequence==140 &&
      evidence->payload==std::vector<std::uint8_t>{3};
}

bool publish_rollback(const fs::path& dir) {
  const std::vector<fs::path> chain{
      dir/"one.gpa2",dir/"two.gpa2",dir/"three.gpa2"};
  std::array<std::uint8_t,32> scope{};
  scope[0]=1;
  const PluginCapabilityV1 capability{
      0x51554f54455f5631ULL,0x5349474e414c5f31ULL};
  const auto tip=DurablePluginApprovalV1::recover(chain,scope,capability);
  if (!tip) return false;
  PluginApprovalRecordV1 rollback{};
  rollback.manifest=tip->manifest;
  rollback.manifest.generation=4;
  rollback.manifest.effective_sequence=160;
  rollback.manifest.stage=PluginRolloutStageV1::Rollback;
  rollback.prior_approval_digest=tip->approval_digest;
  const auto path=dir/"four.gpa2";
  return DurablePluginApprovalV1::publish(path,rollback,chain) &&
      ::chmod(path.c_str(),0444)==0;
}

bool history_as(uid_t user,gid_t group,const fs::path& dir) {
  if (::setgroups(0,nullptr)!=0 || ::setgid(group)!=0 ||
      ::setuid(user)!=0 || ::geteuid()!=user || user==0) return false;
  const std::vector<fs::path> promoted{
      dir/"one.gpa2",dir/"two.gpa2",dir/"three.gpa2"};
  auto current=promoted;
  current.push_back(dir/"four.gpa2");
  std::array<std::uint8_t,32> scope{};
  scope[0]=1;
  const PluginCapabilityV1 capability{
      0x51554f54455f5631ULL,0x5349474e414c5f31ULL};
  const auto tip=DurablePluginApprovalV1::recover(promoted,scope,capability);
  const auto selected=DurablePluginApprovalV1::select_promotion_history(
      current,scope,capability,140);
  return tip && selected && selected->selected==*tip &&
      selected->current.manifest.stage==PluginRolloutStageV1::Rollback &&
      !DurablePluginApprovalV1::select_promotion_history(
          current,scope,capability,160) &&
      !DurablePluginApprovalV1::select_promotion_history(
          current,scope,{capability.high,capability.low^1},140);
}
}

int main(int argc,char** argv) {
  if (argc!=5 || ::geteuid()!=0) return 2;
  try {
    const auto user=static_cast<uid_t>(std::stoul(argv[1]));
    const auto group=static_cast<gid_t>(std::stoul(argv[2]));
#ifdef __APPLE__
    constexpr char pattern[]="/private/var/db/gtrader-promotion-XXXXXX";
#else
    constexpr char pattern[]="/var/lib/gtrader-promotion-XXXXXX";
#endif
    std::array<char,sizeof(pattern)> folder{};
    std::copy_n(pattern,sizeof(pattern),folder.begin());
    if (!::mkdtemp(folder.data())) return 3;
    const fs::path dir(folder.data());
    const auto cleanup=[&] { std::error_code error; fs::remove_all(dir,error); };
    const auto helper=dir/"helper";
    const auto module=dir/"module";
    bool ready=::chmod(dir.c_str(),0755)==0 &&
        fs::copy_file(argv[3],helper) && fs::copy_file(argv[4],module) &&
        ::chmod(helper.c_str(),0555)==0 && ::chmod(module.c_str(),0444)==0 &&
        publish_chain(dir,helper,module);
    if (!ready) { cleanup(); return 4; }
    const pid_t child=::fork();
    if (child==0) _exit(evaluate_as(user,group,dir,helper,module) ? 0 : 5);
    int status{};
    bool waited=child>0 && ::waitpid(child,&status,0)==child &&
        WIFEXITED(status) && WEXITSTATUS(status)==0;
    if (!waited || !publish_rollback(dir)) { cleanup(); return 6; }
    const pid_t history_child=::fork();
    if (history_child==0) _exit(history_as(user,group,dir) ? 0 : 8);
    waited=history_child>0 && ::waitpid(history_child,&status,0)==history_child;
    cleanup();
    return waited && WIFEXITED(status) && WEXITSTATUS(status)==0 ? 0 : 9;
  } catch (...) { return 7; }
}

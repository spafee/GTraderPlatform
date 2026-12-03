#include <gtrader/runtime/approved_plugin_session_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/runtime/plugin_sha256_v1.hpp>
#include <gtrader/runtime/plugin_operator_owned_path_v1.hpp>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
std::array<std::uint8_t,32> digest(const char* path) {
  const int fd=::open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  assert(fd>=0);
  std::array<std::uint8_t,32> value{};
  assert(gtrader::runtime::plugin_sha256_fd_v1(fd,value));
  ::close(fd);
  return value;
}
}

int main(int argc,char** argv) {
  assert(argc==3);
  using namespace gtrader::runtime;
  namespace fs=std::filesystem;
  std::array<char,64> folder{};
  const char* pattern="/tmp/gtrader-approved-plugin-XXXXXX";
  std::copy(pattern,pattern+std::char_traits<char>::length(pattern)+1,
      folder.begin());
  assert(::mkdtemp(folder.data()));
  const fs::path dir(folder.data());
  const fs::path first_path=dir/"generation-1.gpa2";
  const fs::path second_path=dir/"generation-2.gpa2";
  const fs::path third_path=dir/"generation-3.gpa2";
  const fs::path promotion_path=dir/"promotion-3.gpa2";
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
  m.module_digest=digest(argv[2]);
  m.helper_digest=digest(argv[1]);
  m.configuration_digest[0]=4;
  m.first_sequence=100;
  m.last_sequence=300;
  m.every_nth=2;
  const PluginApprovalExpectationV1 expected{m.scope_digest,
      m.configuration_digest,m.capability,1,1,2,1};
  assert(DurablePluginApprovalV1::publish(first_path,first,{}));
  const std::vector<fs::path> first_chain{first_path};
  auto session=ApprovedPluginSessionV1::load(
      argv[2],argv[1],first_chain,expected);
  assert(session && session->manifest()==m);
  assert(!ApprovedPluginSessionV1::load(
      argv[1],argv[1],first_chain,expected));
  assert(!ApprovedPluginSessionV1::load(
      argv[2],argv[2],first_chain,expected));
  const std::array<std::uint8_t,2> input{1,2};
  const auto evidence=session->evaluate_with_evidence(
      100,input,std::chrono::seconds(2));
  assert(evidence && evidence->source_sequence==100 &&
      evidence->payload==std::vector<std::uint8_t>{3} &&
      evidence->approval==*DurablePluginApprovalV1::recover(
          first_chain,m.scope_digest,m.capability));
  assert(session->evaluate(100,input,std::chrono::seconds(2))==
      std::optional(std::vector<std::uint8_t>{3}));
  assert(!session->evaluate(101,input,std::chrono::seconds(2)));
  auto wrong=expected;
  wrong.configuration_digest[0]^=1;
  assert(!ApprovedPluginSessionV1::load(
      argv[2],argv[1],first_chain,wrong));
  {
    HotPathIoScopeV1 owner_scope;
    assert(!session->evaluate(100,input,std::chrono::seconds(2)));
  }
  auto second=first;
  second.manifest.generation=2;
  second.manifest.effective_sequence=120;
  second.manifest.stage=PluginRolloutStageV1::CanaryVetoOnly;
  second.prior_approval_digest=DurablePluginApprovalV1::recover(
      first_chain,m.scope_digest,m.capability)->approval_digest;
  assert(DurablePluginApprovalV1::publish(second_path,second,first_chain));
  const std::vector<fs::path> second_chain{first_path,second_path};
  auto canary=ApprovedPluginSessionV1::load(
      argv[2],argv[1],second_chain,expected);
  assert(canary && canary->manifest()==second.manifest);
  assert(!canary->evaluate(118,input,std::chrono::seconds(2)));
  assert(canary->evaluate(120,input,std::chrono::seconds(2))==
      std::optional(std::vector<std::uint8_t>{3}));
  auto promotion=second;
  promotion.manifest.generation=3;
  promotion.manifest.effective_sequence=140;
  promotion.manifest.stage=PluginRolloutStageV1::PromotionCandidate;
  promotion.prior_approval_digest=DurablePluginApprovalV1::recover(
      second_chain,m.scope_digest,m.capability)->approval_digest;
  assert(DurablePluginApprovalV1::publish(
      promotion_path,promotion,second_chain));
  const std::vector<fs::path> promotion_chain{
      first_path,second_path,promotion_path};
  assert(!ApprovedPluginSessionV1::load(
      argv[2],argv[1],promotion_chain,expected));
  assert(detail::plugin_operator_owned_path_v1("/usr/bin/true"));
  assert(!detail::plugin_operator_owned_path_v1(promotion_path));
  // Root-owned binaries alone cannot activate a user-owned GPA2 chain.
  const char* system_binary="/usr/bin/true";
  auto system_first=first;
  system_first.manifest.module_digest=digest(system_binary);
  system_first.manifest.helper_digest=system_first.manifest.module_digest;
  const fs::path system_first_path=dir/"system-1.gpa2";
  const fs::path system_second_path=dir/"system-2.gpa2";
  const fs::path system_third_path=dir/"system-3.gpa2";
  assert(DurablePluginApprovalV1::publish(system_first_path,system_first,{}));
  const std::vector<fs::path> system_first_chain{system_first_path};
  auto system_second=system_first;
  system_second.manifest.generation=2;
  system_second.manifest.effective_sequence=120;
  system_second.manifest.stage=PluginRolloutStageV1::CanaryVetoOnly;
  system_second.prior_approval_digest=DurablePluginApprovalV1::recover(
      system_first_chain,m.scope_digest,m.capability)->approval_digest;
  assert(DurablePluginApprovalV1::publish(
      system_second_path,system_second,system_first_chain));
  const std::vector<fs::path> system_second_chain{
      system_first_path,system_second_path};
  auto system_third=system_second;
  system_third.manifest.generation=3;
  system_third.manifest.effective_sequence=140;
  system_third.manifest.stage=PluginRolloutStageV1::PromotionCandidate;
  system_third.prior_approval_digest=DurablePluginApprovalV1::recover(
      system_second_chain,m.scope_digest,m.capability)->approval_digest;
  assert(DurablePluginApprovalV1::publish(
      system_third_path,system_third,system_second_chain));
  const std::vector<fs::path> system_chain{
      system_first_path,system_second_path,system_third_path};
  assert(!ApprovedPluginSessionV1::load(
      system_binary,system_binary,system_chain,expected));
  auto rollback=second;
  rollback.manifest.generation=3;
  rollback.manifest.effective_sequence=140;
  rollback.manifest.stage=PluginRolloutStageV1::Rollback;
  rollback.prior_approval_digest=DurablePluginApprovalV1::recover(
      second_chain,m.scope_digest,m.capability)->approval_digest;
  assert(DurablePluginApprovalV1::publish(third_path,rollback,second_chain));
  const std::vector<fs::path> rollback_chain{
      first_path,second_path,third_path};
  auto rolled_back=ApprovedPluginSessionV1::load(
      argv[2],argv[1],rollback_chain,expected);
  assert(rolled_back && !rolled_back->evaluate(
      140,input,std::chrono::seconds(2)));
  fs::remove_all(dir);
  assert(!canary->evaluate(120,input,std::chrono::seconds(2)));
}

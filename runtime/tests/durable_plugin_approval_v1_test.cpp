#include <gtrader/runtime/durable_plugin_approval_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

int main() {
  using namespace gtrader::runtime;
  namespace fs=std::filesystem;
  std::array<char,64> folder{};
  const char* pattern="/tmp/gtrader-plugin-approval-XXXXXX";
  std::copy(pattern,pattern+std::char_traits<char>::length(pattern)+1,
      folder.begin());
  assert(::mkdtemp(folder.data()));
  const fs::path dir(folder.data());
  const auto first_path=dir/"generation-1.gpa2";
  const auto second_path=dir/"generation-2.gpa2";
  const auto third_path=dir/"generation-3.gpa2";
  const auto fourth_path=dir/"generation-4.gpa2";
  PluginApprovalRecordV1 first{};
  auto& m=first.manifest;
  m.generation=1;
  m.effective_sequence=100;
  m.capability={1,2};
  m.abi_version=GTRADER_PLUGIN_ABI_V1;
  m.input_schema_version=1;
  m.output_schema_version=1;
  m.input_bytes=32;
  m.output_bytes=1;
  m.scope_digest[0]=1;
  m.module_digest[0]=2;
  m.helper_digest[0]=3;
  m.configuration_digest[0]=4;
  m.first_sequence=100;
  m.last_sequence=300;
  m.every_nth=2;
  assert(DurablePluginApprovalV1::publish(first_path,first,{}));
  assert(!DurablePluginApprovalV1::publish(first_path,first,{}));
  const std::vector<fs::path> first_chain{first_path};
  const auto first_tip=DurablePluginApprovalV1::recover(
      first_chain,m.scope_digest,m.capability);
  assert(first_tip && first_tip->manifest==m);
  auto wrong_scope=m.scope_digest;
  wrong_scope[0]^=1;
  assert(!DurablePluginApprovalV1::recover(
      first_chain,wrong_scope,m.capability));
  auto second=first;
  second.manifest.generation=2;
  second.manifest.effective_sequence=120;
  second.manifest.stage=PluginRolloutStageV1::CanaryVetoOnly;
  second.prior_approval_digest=first_tip->approval_digest;
  {
    HotPathIoScopeV1 owner_scope;
    assert(!DurablePluginApprovalV1::publish(second_path,second,first_chain));
    assert(!DurablePluginApprovalV1::recover(
        first_chain,m.scope_digest,m.capability));
  }
  auto bad=second;
  bad.prior_approval_digest[0]^=1;
  assert(!DurablePluginApprovalV1::publish(second_path,bad,first_chain));
  assert(DurablePluginApprovalV1::publish(second_path,second,first_chain));
  const std::vector<fs::path> chain{first_path,second_path};
  const auto tip=DurablePluginApprovalV1::recover(
      chain,m.scope_digest,m.capability);
  assert(tip && tip->manifest==second.manifest);
  auto promoted=second;
  promoted.manifest.generation=3;
  promoted.manifest.effective_sequence=140;
  promoted.manifest.stage=PluginRolloutStageV1::PromotionCandidate;
  promoted.prior_approval_digest=tip->approval_digest;
  assert(DurablePluginApprovalV1::publish(third_path,promoted,chain));
  const std::vector<fs::path> promoted_chain{
      first_path,second_path,third_path};
  const auto promoted_tip=DurablePluginApprovalV1::recover(
      promoted_chain,m.scope_digest,m.capability);
  assert(promoted_tip && promoted_tip->manifest==promoted.manifest);
  auto rollback=promoted;
  rollback.manifest.generation=4;
  rollback.manifest.effective_sequence=160;
  rollback.manifest.stage=PluginRolloutStageV1::Rollback;
  rollback.prior_approval_digest=promoted_tip->approval_digest;
  assert(DurablePluginApprovalV1::publish(fourth_path,rollback,promoted_chain));
  const std::vector<fs::path> rollback_chain{
      first_path,second_path,third_path,fourth_path};
  assert(DurablePluginApprovalV1::recover(
      rollback_chain,m.scope_digest,m.capability)->manifest==rollback.manifest);
  // User-owned approval paths never become authoritative promotion history.
  assert(!DurablePluginApprovalV1::select_promotion_history(
      rollback_chain,m.scope_digest,m.capability,140));
  assert(!DurablePluginApprovalV1::recover(
      std::vector<fs::path>{second_path,first_path},m.scope_digest,m.capability));
  assert(::chmod(second_path.c_str(),0600)==0);
  assert(!DurablePluginApprovalV1::recover(chain,m.scope_digest,m.capability));
  assert(::chmod(second_path.c_str(),0400)==0);
  assert(DurablePluginApprovalV1::recover(chain,m.scope_digest,m.capability));
  assert(::chmod(first_path.c_str(),0600)==0);
  const int tamper=::open(first_path.c_str(),O_WRONLY|O_CLOEXEC);
  assert(tamper>=0);
  const std::uint8_t wrong=0;
  assert(::pwrite(tamper,&wrong,1,76)==1);
  ::close(tamper);
  assert(::chmod(first_path.c_str(),0400)==0);
  assert(!DurablePluginApprovalV1::recover(
      rollback_chain,m.scope_digest,m.capability));
  fs::remove_all(dir);
}

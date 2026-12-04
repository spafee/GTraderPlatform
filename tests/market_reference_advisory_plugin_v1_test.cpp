#include <gtrader/market_reference/advisory_plugin_v1.hpp>
#include <gtrader/market_reference/durable_market_reference_v1.hpp>
#include <gtrader/market_reference/reference_advisory_plugin.h>
#include <gtrader/strategy_sim/detail/quote_signal_sha256_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <algorithm>
#include <cassert>
#include <filesystem>
#include <fcntl.h>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

int main(int argc,char** argv) {
  assert(argc==4);
  using namespace gtrader;
  namespace fs=std::filesystem;
  const int fd=::open(argv[1],O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  assert(fd>=0);
  std::array<std::uint8_t,32> digest{};
  assert(strategy_sim::detail::quote_signal_sha256_fd_v1(fd,digest));
  ::close(fd);
  const int helper_fd=::open(argv[2],O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  assert(helper_fd>=0);
  std::array<std::uint8_t,32> helper_digest{};
  assert(strategy_sim::detail::quote_signal_sha256_fd_v1(
      helper_fd,helper_digest));
  ::close(helper_fd);
  const auto dir=fs::temp_directory_path()/
      ("gtrader-reference-plugin-"+std::to_string(::getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  const auto path=dir/"reference.grf1";
  const contracts::MarketReferenceV1 reference{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {3,4,5,1},{6,7,1,1,2,{1,2},{1,0},{100,0}}};
  market_reference::DurableMarketReferenceV1 writer(path);
  assert(writer.healthy());
  assert(writer.publish(1,reference)==
      market_reference::ReferencePublishStatusV1::Published);
  const auto first=writer.current();
  assert(first && market_reference::DurableMarketReferenceV1::verify_current(*first));
  auto advisory=market_reference::ReferenceAdvisoryPluginV1::load(
      argv[1],argv[2],digest,helper_digest);
  assert(advisory);
  assert(advisory->evaluate(*first,1)==std::optional(true));
  assert(advisory->evaluate(*first,2)==std::optional(false));
  const auto approval_path=dir/"generation-1.gpa2";
  std::array<std::uint8_t,32> scope_digest{},configuration_digest{};
  assert(market_reference::reference_advisory_plugin_digests_v1(
      *first,1,scope_digest,configuration_digest));
  runtime::PluginApprovalRecordV1 approval{};
  auto& manifest=approval.manifest;
  manifest.generation=1;
  manifest.effective_sequence=1;
  manifest.capability={GTRADER_REFERENCE_ADVISORY_CAPABILITY_HIGH,
      GTRADER_REFERENCE_ADVISORY_CAPABILITY_LOW};
  manifest.abi_version=GTRADER_PLUGIN_ABI_V1;
  manifest.input_schema_version=1;
  manifest.output_schema_version=1;
  manifest.input_bytes=sizeof(gtrader_reference_advisory_input_v1);
  manifest.output_bytes=1;
  manifest.scope_digest=scope_digest;
  manifest.module_digest=digest;
  manifest.helper_digest=helper_digest;
  manifest.configuration_digest=configuration_digest;
  manifest.first_sequence=1;
  manifest.last_sequence=5;
  manifest.every_nth=2;
  assert(runtime::DurablePluginApprovalV1::publish(
      approval_path,approval,{}));
  const std::vector<fs::path> chain{approval_path};
  auto approved=market_reference::ReferenceAdvisoryPluginV1::load_approved(
      argv[1],argv[2],chain,*first,1);
  assert(approved && approved->evaluate(*first,1)==std::optional(true));
  assert(!market_reference::ReferenceAdvisoryPluginV1::load_approved(
      argv[1],argv[2],chain,*first,2));
  auto canary=approval;
  canary.manifest.generation=2;
  canary.manifest.effective_sequence=2;
  canary.manifest.stage=runtime::PluginRolloutStageV1::CanaryVetoOnly;
  canary.prior_approval_digest=runtime::DurablePluginApprovalV1::recover(
      chain,scope_digest,manifest.capability)->approval_digest;
  const auto canary_path=dir/"generation-2.gpa2";
  assert(runtime::DurablePluginApprovalV1::publish(
      canary_path,canary,chain));
  const std::vector<fs::path> canary_chain{approval_path,canary_path};
  auto promoted=canary;
  promoted.manifest.generation=3;
  promoted.manifest.effective_sequence=3;
  promoted.manifest.stage=runtime::PluginRolloutStageV1::PromotionCandidate;
  promoted.prior_approval_digest=runtime::DurablePluginApprovalV1::recover(
      canary_chain,scope_digest,manifest.capability)->approval_digest;
  const auto promoted_path=dir/"generation-3.gpa2";
  assert(runtime::DurablePluginApprovalV1::publish(
      promoted_path,promoted,canary_chain));
  const std::vector<fs::path> promoted_chain{
      approval_path,canary_path,promoted_path};
  assert(!market_reference::ReferenceAdvisoryPluginV1::load_approved(
      argv[1],argv[2],promoted_chain,*first,1));
  auto wrong=digest;
  wrong[0]^=1;
  auto mismatch=market_reference::ReferenceAdvisoryPluginV1::load(
      argv[1],argv[2],wrong,helper_digest);
  assert(mismatch && !mismatch->evaluate(*first,1));
  auto wrong_helper_digest=helper_digest;
  wrong_helper_digest[0]^=1;
  auto wrong_helper=market_reference::ReferenceAdvisoryPluginV1::load(
      argv[1],argv[2],digest,wrong_helper_digest);
  assert(wrong_helper && !wrong_helper->evaluate(*first,1));
  const int other_fd=::open(argv[3],O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  assert(other_fd>=0);
  std::array<std::uint8_t,32> other_digest{};
  assert(strategy_sim::detail::quote_signal_sha256_fd_v1(
      other_fd,other_digest));
  ::close(other_fd);
  const auto other=market_reference::ReferenceAdvisoryPluginV1::load(
      argv[3],argv[2],other_digest,helper_digest);
  assert(other && !other->evaluate(*first,1));
  auto second=reference;
  second.instrument.revision=2;
  assert(writer.publish(2,second)==
      market_reference::ReferencePublishStatusV1::Published);
  assert(!advisory->evaluate(*first,1));
  assert(!approved->evaluate(*first,1));
  const auto current=writer.current();
  assert(current && advisory->evaluate(*current,1)==std::optional(true));
  assert(!approved->evaluate(*current,1));
  {
    runtime::HotPathIoScopeV1 owner_scope;
    assert(!advisory->evaluate(*current,1));
    assert(!approved->evaluate(*current,1));
  }
  fs::remove_all(dir);
}

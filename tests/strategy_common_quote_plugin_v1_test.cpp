#include <gtrader/strategy_sim/common_quote_signal_plugin_v1.hpp>
#include <gtrader/strategy_sim/detail/quote_signal_sha256_v1.hpp>
#include <gtrader/strategy_sim/quote_signal_plugin_v1.hpp>
#include <gtrader/strategy_sim/quote_signal_plugin.h>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

int main(int argc,char** argv) {
  assert(argc==6);
  using namespace gtrader;
  using namespace gtrader::strategy_sim;
  constexpr QuoteSourceV1 source{1,20,3,7};
  StrategyIntentConfigV1 config{
      source,10,300,7,99,contracts::Side::Buy,105,4,1000,10,10};
  NormalizedTopOfBookV1 quote{
      source,1,7,99,100,101,{2,1,20241128},100,104,2,3};
  const auto approved_config=config;
  const auto approved_quote=quote;
  const int fd=::open(argv[3],O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  assert(fd>=0);
  std::array<std::uint8_t,32> digest{};
  assert(detail::quote_signal_sha256_fd_v1(fd,digest));
  ::close(fd);
  const int helper_fd=::open(argv[4],O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  assert(helper_fd>=0);
  std::array<std::uint8_t,32> helper_digest{};
  assert(detail::quote_signal_sha256_fd_v1(helper_fd,helper_digest));
  ::close(helper_fd);
  auto old=QuoteSignalPluginV1::load(argv[1],argv[2]);
  auto common=CommonQuoteSignalPluginV1::load(
      argv[3],argv[4],digest,helper_digest);
  assert(old && common);
  assert(old->evaluate(quote,config,105)==std::optional(true));
  assert(common->evaluate(quote,config,105)==std::optional(true));
  quote.ask_ticks=106;
  assert(old->evaluate(quote,config,105)==std::optional(false));
  assert(common->evaluate(quote,config,105)==std::optional(false));
  config.side=contracts::Side::Sell;
  quote.bid_ticks=106;
  assert(old->evaluate(quote,config,105)==std::optional(true));
  assert(common->evaluate(quote,config,105)==std::optional(true));
  quote.bid_ticks=104;
  assert(old->evaluate(quote,config,105)==std::optional(false));
  assert(common->evaluate(quote,config,105)==std::optional(false));
  auto wrong_digest=digest;
  wrong_digest[0]^=1;
  auto wrong=CommonQuoteSignalPluginV1::load(
      argv[3],argv[4],wrong_digest,helper_digest);
  assert(wrong && !wrong->evaluate(quote,config,105));
  auto wrong_helper_digest=helper_digest;
  wrong_helper_digest[0]^=1;
  auto wrong_helper=CommonQuoteSignalPluginV1::load(
      argv[3],argv[4],digest,wrong_helper_digest);
  assert(wrong_helper && !wrong_helper->evaluate(quote,config,105));
  const int bad_fd=::open(argv[5],O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  assert(bad_fd>=0);
  std::array<std::uint8_t,32> bad_digest{};
  assert(detail::quote_signal_sha256_fd_v1(bad_fd,bad_digest));
  ::close(bad_fd);
  auto bad=CommonQuoteSignalPluginV1::load(
      argv[5],argv[4],bad_digest,helper_digest);
  assert(bad && !bad->evaluate(quote,config,105));
  std::array<char,64> folder{};
  const char* pattern="/tmp/gtrader-strategy-common-XXXXXX";
  std::copy(pattern,pattern+std::char_traits<char>::length(pattern)+1,
      folder.begin());
  assert(::mkdtemp(folder.data()));
  const std::filesystem::path approval_dir(folder.data());
  const auto approval_path=approval_dir/"generation-1.gpa2";
  std::array<std::uint8_t,32> scope_digest{},configuration_digest{};
  assert(common_quote_plugin_digests_v1(
      approved_config,scope_digest,configuration_digest));
  runtime::PluginApprovalRecordV1 approval{};
  auto& manifest=approval.manifest;
  manifest.generation=1;
  manifest.effective_sequence=1;
  manifest.capability={0x51554f54455f5631ULL,0x5349474e414c5f31ULL};
  manifest.abi_version=GTRADER_PLUGIN_ABI_V1;
  manifest.input_schema_version=1;
  manifest.output_schema_version=1;
  manifest.input_bytes=sizeof(gtrader_quote_signal_input_v1);
  manifest.output_bytes=1;
  manifest.scope_digest=scope_digest;
  manifest.module_digest=digest;
  manifest.helper_digest=helper_digest;
  manifest.configuration_digest=configuration_digest;
  manifest.first_sequence=1;
  manifest.last_sequence=10;
  manifest.every_nth=2;
  assert(runtime::DurablePluginApprovalV1::publish(
      approval_path,approval,{}));
  const std::vector<std::filesystem::path> chain{approval_path};
  auto approved=CommonQuoteSignalPluginV1::load_approved(
      argv[3],argv[4],chain,approved_config);
  assert(approved && approved->evaluate(
      approved_quote,approved_config,105)==std::optional(true));
  const auto approved_evidence=approved->evaluate_approved_with_evidence(
      approved_quote,approved_config,105);
  assert(approved_evidence && approved_evidence->signal_value() &&
      approved_evidence->approved_evaluation().source_sequence==approved_quote.sequence &&
      approved_evidence->approved_evaluation().approval==
          *runtime::DurablePluginApprovalV1::recover(
              chain,scope_digest,manifest.capability));
  assert(!common->evaluate_approved_with_evidence(
      approved_quote,approved_config,105));
  auto other_config=approved_config;
  ++other_config.instrument;
  assert(!CommonQuoteSignalPluginV1::load_approved(
      argv[3],argv[4],chain,other_config));
  assert(!approved->evaluate_approved_with_evidence(
      approved_quote,other_config,105));
  assert(!approved->evaluate(approved_quote,other_config,105));
  auto other_quote=approved_quote;
  ++other_quote.source.epoch;
  assert(!approved->evaluate(other_quote,approved_config,105));
  other_quote=approved_quote;
  other_quote.sequence=2;
  assert(!approved->evaluate(other_quote,approved_config,105));
  auto canary=approval;
  canary.manifest.generation=2;
  canary.manifest.effective_sequence=3;
  canary.manifest.stage=runtime::PluginRolloutStageV1::CanaryVetoOnly;
  canary.prior_approval_digest=runtime::DurablePluginApprovalV1::recover(
      chain,scope_digest,manifest.capability)->approval_digest;
  const auto canary_path=approval_dir/"generation-2.gpa2";
  assert(runtime::DurablePluginApprovalV1::publish(
      canary_path,canary,chain));
  const std::vector<std::filesystem::path> canary_chain{
      approval_path,canary_path};
  auto promoted=canary;
  promoted.manifest.generation=3;
  promoted.manifest.effective_sequence=5;
  promoted.manifest.stage=runtime::PluginRolloutStageV1::PromotionCandidate;
  promoted.prior_approval_digest=runtime::DurablePluginApprovalV1::recover(
      canary_chain,scope_digest,manifest.capability)->approval_digest;
  const auto promoted_path=approval_dir/"generation-3.gpa2";
  assert(runtime::DurablePluginApprovalV1::publish(
      promoted_path,promoted,canary_chain));
  const std::vector<std::filesystem::path> promoted_chain{
      approval_path,canary_path,promoted_path};
  assert(!CommonQuoteSignalPluginV1::load_approved(
      argv[3],argv[4],promoted_chain,approved_config));
  auto rollback=promoted;
  rollback.manifest.generation=4;
  rollback.manifest.effective_sequence=7;
  rollback.manifest.stage=runtime::PluginRolloutStageV1::Rollback;
  rollback.prior_approval_digest=runtime::DurablePluginApprovalV1::recover(
      promoted_chain,scope_digest,manifest.capability)->approval_digest;
  const auto rollback_path=approval_dir/"generation-4.gpa2";
  assert(runtime::DurablePluginApprovalV1::publish(
      rollback_path,rollback,promoted_chain));
  const std::vector<std::filesystem::path> rollback_chain{
      approval_path,canary_path,promoted_path,rollback_path};
  auto rolled_back=CommonQuoteSignalPluginV1::load_approved(
      argv[3],argv[4],rollback_chain,approved_config);
  other_quote.sequence=7;
  assert(rolled_back && !rolled_back->evaluate(
      other_quote,approved_config,105));
  {
    runtime::HotPathIoScopeV1 owner_scope;
    assert(!common->evaluate(quote,config,105));
    assert(!approved->evaluate(approved_quote,approved_config,105));
  }
  std::filesystem::remove_all(approval_dir);
}

#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/strategy_sim/quote_signal_plugin_v1.hpp>
#include <gtrader/strategy_sim/strategy_quote_event_loop_v1.hpp>
#ifdef GTRADER_PLUGIN_SHA256_AVAILABLE
#include <gtrader/strategy_sim/detail/quote_signal_sha256_v1.hpp>
#include <fcntl.h>
#endif

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>

namespace {
using namespace gtrader;
using namespace gtrader::strategy_sim;
using Submit=runtime::PartitionSubmitStatusV1;
using Start=StrategyQuoteStartStatusV1;
using Mode=DecisionJournalOpenModeV1;
using Shadow=StrategyQuoteShadowStatusV1;
constexpr QuoteSourceV1 kSource{1,20,3,7};
constexpr StrategyIntentConfigV1 kConfig{
    kSource,10,300,7,99,contracts::Side::Buy,105,4,1000,10,10};
constexpr NormalizedTopOfBookV1 kQuote{
    kSource,1,7,99,100,101,{2,1,20241128},100,104,2,3};

StrategyQuoteCompletionV1 submit(StrategyQuoteEventLoopV1& loop,
    const NormalizedTopOfBookV1& quote,std::uint64_t observed_at) {
  assert(loop.try_submit(quote,observed_at)==Submit::Accepted);
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
  do {
    (void)loop.tick();
    if (auto completion=loop.try_take()) return *completion;
    std::this_thread::yield();
  } while (std::chrono::steady_clock::now()<deadline);
  std::abort();
}

void verify_abi(char** argv) {
  auto matching=QuoteSignalPluginV1::load(argv[1],argv[8]);
  auto inverted=QuoteSignalPluginV1::load(argv[2],argv[8]);
  auto bad_signal=QuoteSignalPluginV1::load(argv[5],argv[8]);
  assert(matching && inverted && bad_signal);
  assert(!QuoteSignalPluginV1::load("relative/strategy-module",argv[8]));
  assert(!QuoteSignalPluginV1::load(argv[1],"relative/helper"));
  assert(!QuoteSignalPluginV1::load(argv[1],argv[8],
      QuoteSignalArtifactRequirementV1{true,{}}));
#ifndef GTRADER_PLUGIN_SHA256_AVAILABLE
  QuoteSignalArtifactSha256V1 unsupported{};
  unsupported.fill(1);
  assert(!QuoteSignalPluginV1::load(argv[1],argv[8],{true,unsupported}));
#endif
  assert(matching->evaluate(kQuote,kConfig,105)==std::optional(true));
  assert(inverted->evaluate(kQuote,kConfig,105)==std::optional(false));
  assert(!bad_signal->evaluate(kQuote,kConfig,105));
  const int saved_stdin=::dup(STDIN_FILENO),saved_stdout=::dup(STDOUT_FILENO);
  assert(saved_stdin>=0 && saved_stdout>=0);
  assert(::close(STDIN_FILENO)==0 && ::close(STDOUT_FILENO)==0);
  const auto closed_stdio_result=matching->evaluate(kQuote,kConfig,105);
  assert(::dup2(saved_stdin,STDIN_FILENO)==STDIN_FILENO);
  assert(::dup2(saved_stdout,STDOUT_FILENO)==STDOUT_FILENO);
  ::close(saved_stdin);
  ::close(saved_stdout);
  assert(closed_stdio_result==std::optional(true));
  for (int index : {3,4,6,7,9,10,11,12,13,14}) {
    auto candidate=QuoteSignalPluginV1::load(argv[index],argv[8]);
    assert(candidate);
    const auto started=std::chrono::steady_clock::now();
    assert(!candidate->evaluate(kQuote,kConfig,105));
    assert(std::chrono::steady_clock::now()-started<std::chrono::seconds(4));
  }
  const runtime::HotPathIoScopeV1 owner_tick;
  assert(!QuoteSignalPluginV1::load(argv[1],argv[8]));
  assert(!matching->evaluate(kQuote,kConfig,105));
}

#ifdef GTRADER_PLUGIN_SHA256_AVAILABLE
QuoteSignalArtifactSha256V1 digest_of(const std::filesystem::path& path) {
  const int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC);
  assert(fd>=0);
  QuoteSignalArtifactSha256V1 digest{};
  const bool okay=detail::quote_signal_sha256_fd_v1(fd,digest);
  ::close(fd);
  assert(okay);
  return digest;
}
void verify_artifact(char** argv,const std::filesystem::path& dir) {
  const auto expected=digest_of(argv[1]);
  const QuoteSignalArtifactRequirementV1 required{true,expected};
  auto correct=QuoteSignalPluginV1::load(argv[1],argv[8],required);
  assert(correct && correct->evaluate(kQuote,kConfig,105)==std::optional(true));
  auto wrong=expected;
  wrong[0]^=0x80;
  auto mismatch=QuoteSignalPluginV1::load(argv[1],argv[8],{true,wrong});
  assert(mismatch && !mismatch->evaluate(kQuote,kConfig,105));
  assert(!QuoteSignalPluginV1::load(argv[1],argv[8],
      {true,QuoteSignalArtifactSha256V1{}}));

  const auto copied=dir/"verified-plugin.dylib";
  const auto replacement=dir/"replacement-plugin.dylib";
  std::filesystem::copy_file(argv[1],copied);
  auto bound=QuoteSignalPluginV1::load(copied,argv[8],
      {true,digest_of(copied)});
  assert(bound);
  std::filesystem::copy_file(argv[2],replacement);
  std::filesystem::rename(replacement,copied);
  assert(!bound->evaluate(kQuote,kConfig,105));

  const auto manipulated=dir/"manipulated-plugin.dylib";
  std::filesystem::copy_file(argv[1],manipulated);
  auto checked=QuoteSignalPluginV1::load(manipulated,argv[8],
      {true,digest_of(manipulated)});
  assert(checked);
  const int fd=::open(manipulated.c_str(),O_RDWR|O_CLOEXEC);
  assert(fd>=0);
  const auto last=static_cast<off_t>(std::filesystem::file_size(manipulated)-1);
  unsigned char byte{};
  assert(::pread(fd,&byte,1,last)==1);
  byte^=0x01;
  assert(::pwrite(fd,&byte,1,last)==1 && ::fsync(fd)==0);
  ::close(fd);
  assert(!checked->evaluate(kQuote,kConfig,105));

  const auto raced=dir/"raced-plugin.dylib";
  std::filesystem::copy_file(argv[15],raced);
  std::filesystem::copy_file(argv[2],raced.string()+".next");
  auto racing=QuoteSignalPluginV1::load(raced,argv[8],
      {true,digest_of(raced)});
  assert(racing && !racing->evaluate(kQuote,kConfig,105));
}
#endif
}

int main(int argc,char** argv) {
  assert(argc==16);
  verify_abi(argv);
  char pattern[]="/tmp/gtrader-strategy-plugin-XXXXXX";
  assert(::mkdtemp(pattern));
  const std::filesystem::path dir(pattern);
#ifdef GTRADER_PLUGIN_SHA256_AVAILABLE
  verify_artifact(argv,dir);
#endif
  const auto writable_helper=dir/"writable-helper";
  const auto writable_module=dir/"writable-module";
  std::filesystem::copy_file(argv[8],writable_helper);
  std::filesystem::copy_file(argv[1],writable_module);
  std::filesystem::permissions(writable_helper,
      std::filesystem::perms::group_write,std::filesystem::perm_options::add);
  std::filesystem::permissions(writable_module,
      std::filesystem::perms::group_write,std::filesystem::perm_options::add);
  assert(!QuoteSignalPluginV1::load(argv[1],writable_helper));
  assert(!QuoteSignalPluginV1::load(writable_module,argv[8]));
  const auto reference_path=dir/"reference.grf";
  const auto decision_path=dir/"decision.gqd";
  const contracts::MarketReferenceV1 reference{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  market_reference::DurableMarketReferenceV1 catalog(reference_path);
  assert(catalog.publish(1,reference)==market_reference::ReferencePublishStatusV1::Published);
  const auto cut=catalog.current();
  assert(cut);
#ifdef GTRADER_PLUGIN_SHA256_AVAILABLE
  {
    const StrategyQuoteShadowConfigV1 shadow{
        argv[1],1,1,1,argv[8],{true,digest_of(argv[1])}};
    StrategyQuoteEventLoopV1 loop(dir/"digest-ok.gqd",kConfig,reference_path,
        Mode::CreateNew,cut,2,{},shadow);
    assert(loop.start()==Start::Ready && loop.bind_owner() && loop.bind_producer());
    const auto recorded=submit(loop,kQuote,105);
    assert(recorded.durability==StrategyQuoteDurabilityV1::Recorded &&
           recorded.decision.intent && recorded.shadow_status==Shadow::Agreement);
    assert(!loop.stop());
  }
  {
    auto wrong=digest_of(argv[1]);
    wrong[0]^=1;
    const StrategyQuoteShadowConfigV1 shadow{
        argv[1],1,1,1,argv[8],{true,wrong}};
    StrategyQuoteEventLoopV1 loop(dir/"digest-wrong.gqd",kConfig,reference_path,
        Mode::CreateNew,cut,2,{},shadow);
    assert(loop.start()==Start::Ready && loop.bind_owner() && loop.bind_producer());
    const auto recorded=submit(loop,kQuote,105);
    assert(recorded.durability==StrategyQuoteDurabilityV1::Recorded &&
           recorded.decision.intent && recorded.shadow_status==Shadow::Unavailable);
    assert(!loop.stop());
  }
#endif
  {
    const StrategyQuoteShadowConfigV1 shadow{argv[2],1,3,2,argv[8]};
    StrategyQuoteEventLoopV1 loop(decision_path,kConfig,reference_path,
        Mode::CreateNew,cut,2,{},shadow);
    assert(loop.start()==Start::Ready && loop.bind_owner() && loop.bind_producer());

    const auto first=submit(loop,kQuote,105);
    assert(first.durability==StrategyQuoteDurabilityV1::Recorded &&
           first.decision.intent && first.decision.intent->intent_id==1001 &&
           first.shadow_status==Shadow::Disagreement);
    const auto replay=submit(loop,kQuote,500);
    assert(replay.durability==StrategyQuoteDurabilityV1::Replay &&
           replay.evaluation_time_ns==105 && replay.shadow_status==Shadow::Skipped);
    auto next=kQuote;
    next.sequence=2;
    assert(submit(loop,next,105).shadow_status==Shadow::Skipped);
    next.sequence=3;
    assert(submit(loop,next,105).shadow_status==Shadow::Disagreement);
    next.sequence=4;
    assert(submit(loop,next,105).shadow_status==Shadow::Skipped);
    assert(!loop.stop());
  }
  {
    const StrategyQuoteShadowConfigV1 shadow{argv[1],1,10,1,argv[8]};
    StrategyQuoteEventLoopV1 loop(decision_path,kConfig,reference_path,
        Mode::RecoverExisting,cut,2,{},shadow);
    assert(loop.start()==Start::Ready && loop.bind_owner() && loop.bind_producer());
    const auto prefix=loop.recovered_prefix();
    assert(prefix.size()==4 && prefix[0].quote==kQuote &&
           prefix[0].decision.intent && prefix[0].decision.intent->intent_id==1001 &&
           prefix[0].evaluation_time_ns==105);
    const auto replay=submit(loop,kQuote,900);
    assert(replay.durability==StrategyQuoteDurabilityV1::Replay &&
           replay.shadow_status==Shadow::Skipped);
    auto next=kQuote;
    next.sequence=5;
    const auto fresh=submit(loop,next,105);
    assert(fresh.durability==StrategyQuoteDurabilityV1::Recorded &&
           fresh.decision.intent && fresh.shadow_status==Shadow::Agreement);
    assert(!loop.stop());
  }
  for (const auto& broken : {dir/"missing-library",std::filesystem::path(argv[5])}) {
    const auto suffix=broken==dir/"missing-library" ? "missing.gqd" : "bad.gqd";
    const StrategyQuoteShadowConfigV1 shadow{broken,1,1,1,argv[8]};
    StrategyQuoteEventLoopV1 loop(dir/suffix,kConfig,reference_path,
        Mode::CreateNew,cut,2,{},shadow);
    assert(loop.start()==Start::Ready && loop.bind_owner() && loop.bind_producer());
    const auto recorded=submit(loop,kQuote,105);
    assert(recorded.durability==StrategyQuoteDurabilityV1::Recorded &&
           recorded.decision.intent && recorded.shadow_status==Shadow::Unavailable);
    assert(!loop.stop());
  }
  for (int index : {9,10,11,12,13,14}) {
    const StrategyQuoteShadowConfigV1 shadow{argv[index],1,1,1,argv[8]};
    StrategyQuoteEventLoopV1 loop(dir/("fault-"+std::to_string(index)+".gqd"),
        kConfig,reference_path,Mode::CreateNew,cut,2,{},shadow);
    assert(loop.start()==Start::Ready && loop.bind_owner() && loop.bind_producer());
    const auto started=std::chrono::steady_clock::now();
    const auto recorded=submit(loop,kQuote,105);
    assert(std::chrono::steady_clock::now()-started<std::chrono::seconds(4));
    assert(recorded.durability==StrategyQuoteDurabilityV1::Recorded &&
           recorded.decision.intent && recorded.shadow_status==Shadow::Unavailable);
    assert(!loop.stop());
  }
  {
    const StrategyQuoteShadowConfigV1 shadow{argv[2],1,1,1,argv[8]};
    StrategyQuoteEventLoopV1 loop(dir/"unavailable.gqd",kConfig,reference_path,
        Mode::CreateNew,cut,2,{},shadow);
    assert(loop.start()==Start::Ready && loop.bind_owner() && loop.bind_producer());
    const auto stale=submit(loop,kQuote,200);
    assert(stale.decision.status==QuoteDecisionStatusV1::Unavailable &&
           !stale.decision.intent && stale.shadow_status==Shadow::Skipped);
    (void)loop.stop();
  }
  {
    const auto path=dir/"empty-sample.gqd";
    const StrategyQuoteShadowConfigV1 shadow{argv[1],1,1,0,argv[8]};
    StrategyQuoteEventLoopV1 loop(path,kConfig,reference_path,Mode::CreateNew,
        cut,2,{},shadow);
    assert(loop.start()==Start::InvalidConfig && !std::filesystem::exists(path));
  }
  std::filesystem::remove_all(dir);
}

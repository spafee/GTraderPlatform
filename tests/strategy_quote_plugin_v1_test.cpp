#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/strategy_sim/quote_signal_plugin_v1.hpp>
#include <gtrader/strategy_sim/strategy_quote_event_loop_v1.hpp>

#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>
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
  auto matching=QuoteSignalPluginV1::load(argv[1]);
  auto inverted=QuoteSignalPluginV1::load(argv[2]);
  auto bad_signal=QuoteSignalPluginV1::load(argv[5]);
  assert(matching && inverted && bad_signal);
  assert(!QuoteSignalPluginV1::load(argv[3]));
  assert(!QuoteSignalPluginV1::load(argv[4]));
  assert(!QuoteSignalPluginV1::load(argv[6]));
  assert(!QuoteSignalPluginV1::load(argv[7]));
  assert(!QuoteSignalPluginV1::load("relative/strategy-module"));
  assert(matching->evaluate(kQuote,kConfig,105)==std::optional(true));
  assert(inverted->evaluate(kQuote,kConfig,105)==std::optional(false));
  assert(!bad_signal->evaluate(kQuote,kConfig,105));
  const runtime::HotPathIoScopeV1 owner_tick;
  assert(!QuoteSignalPluginV1::load(argv[1]));
  assert(!matching->evaluate(kQuote,kConfig,105));
}
}

int main(int argc,char** argv) {
  assert(argc==8);
  verify_abi(argv);
  char pattern[]="/tmp/gtrader-strategy-plugin-XXXXXX";
  assert(::mkdtemp(pattern));
  const std::filesystem::path dir(pattern);
  const auto reference_path=dir/"reference.grf";
  const auto decision_path=dir/"decision.gqd";
  const contracts::MarketReferenceV1 reference{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  market_reference::DurableMarketReferenceV1 catalog(reference_path);
  assert(catalog.publish(1,reference)==market_reference::ReferencePublishStatusV1::Published);
  const auto cut=catalog.current();
  assert(cut);
  {
    const StrategyQuoteShadowConfigV1 shadow{argv[2],1,3,2};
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
    const StrategyQuoteShadowConfigV1 shadow{argv[1],1,10,1};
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
    const StrategyQuoteShadowConfigV1 shadow{broken,1,1,1};
    StrategyQuoteEventLoopV1 loop(dir/suffix,kConfig,reference_path,
        Mode::CreateNew,cut,2,{},shadow);
    assert(loop.start()==Start::Ready && loop.bind_owner() && loop.bind_producer());
    const auto recorded=submit(loop,kQuote,105);
    assert(recorded.durability==StrategyQuoteDurabilityV1::Recorded &&
           recorded.decision.intent && recorded.shadow_status==Shadow::Unavailable);
    assert(!loop.stop());
  }
  {
    const StrategyQuoteShadowConfigV1 shadow{argv[2],1,1,1};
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
    const StrategyQuoteShadowConfigV1 shadow{argv[1],1,1,0};
    StrategyQuoteEventLoopV1 loop(path,kConfig,reference_path,Mode::CreateNew,
        cut,2,{},shadow);
    assert(loop.start()==Start::InvalidConfig && !std::filesystem::exists(path));
  }
  std::filesystem::remove_all(dir);
}

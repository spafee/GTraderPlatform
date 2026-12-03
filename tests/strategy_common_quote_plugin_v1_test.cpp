#include <gtrader/strategy_sim/common_quote_signal_plugin_v1.hpp>
#include <gtrader/strategy_sim/detail/quote_signal_sha256_v1.hpp>
#include <gtrader/strategy_sim/quote_signal_plugin_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <cassert>
#include <fcntl.h>
#include <optional>
#include <unistd.h>

int main(int argc,char** argv) {
  assert(argc==6);
  using namespace gtrader;
  using namespace gtrader::strategy_sim;
  constexpr QuoteSourceV1 source{1,20,3,7};
  StrategyIntentConfigV1 config{
      source,10,300,7,99,contracts::Side::Buy,105,4,1000,10,10};
  NormalizedTopOfBookV1 quote{
      source,1,7,99,100,101,{2,1,20241128},100,104,2,3};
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
  {
    runtime::HotPathIoScopeV1 owner_scope;
    assert(!common->evaluate(quote,config,105));
  }
}

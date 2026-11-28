#include <gtrader/market_reference/durable_market_reference_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <filesystem>
#include <string>
#include <unistd.h>

int main() {
  using namespace gtrader;
  namespace fs=std::filesystem;
  const auto dir=fs::temp_directory_path()/
      ("gtrader-market-reference-capacity-"+std::to_string(::getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  const auto path=dir/"market.grf1";
  market_reference::DurableMarketReferenceV1 writer(path);
  contracts::MarketReferenceV1 value{
      {1,1,"USD",2},{2,1,"UTC"},{3,4,5,1},
      {6,7,1,1,2,{1,2},{1,0},{100,0}}};
  for (std::uint64_t seq=1;seq<=4;++seq) {
    value.instrument.revision=seq;
    assert(writer.publish(seq,value)==
           market_reference::ReferencePublishStatusV1::Published);
  }
  const auto before=*writer.current();
  const auto size=fs::file_size(path);
  value.instrument.revision=5;
  assert(writer.publish(5,value)==
         market_reference::ReferencePublishStatusV1::Unavailable);
  assert(fs::file_size(path)==size);
  assert(market_reference::DurableMarketReferenceV1::verify_current(before));
  fs::remove_all(dir);
}

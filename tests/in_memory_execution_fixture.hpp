#pragma once

#include <gtrader/execution_projection/in_memory_execution_v1.hpp>
#include <gtrader/strategy_sim/quote_message_v1.hpp>

#include <array>
#include <cassert>

namespace gtrader::test {

// Only startup configuration and identifiers are supplied. No decisions,
// plan payloads, journal receipts or fills are loaded from a reference run.
struct MemoryFixture {
  static constexpr std::size_t count=64;
  risk::QuantityRiskScopeV1 scope{1,10,99};
  execution::IngressStreamV1 stream{1,90,7,42};
  runtime::EventEnvelopeV1 initial{701,1,7,90,1,86,0,1};
  strategy_sim::StrategyIntentConfigV1 strategy{
      {1,20,3,7},10,300,7,99,contracts::Side::Buy,100,4,99,count+1,10};
  contracts::MarketReferenceV1 reference{{1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  std::array<oms::Order,count> orders{};
  std::array<execution_projection::InMemoryExecutionSlotV1,count> slots{};

  MemoryFixture() {
    for (std::uint64_t i=0;i<count;++i) {
      orders[i]={1,902+i,1,10,7,99,8,contracts::Side::Buy};
      slots[i]={301+i,1+i,11+i,902+i,1,802+i,86+i,702+i,602+i};
    }
  }
  auto make(std::size_t capacity=count,std::uint64_t limit=4*count) const {
    return execution_projection::InMemoryExecutionV1(scope,limit,stream,31,
        initial,orders,slots,capacity,strategy,reference);
  }
  strategy_sim::NormalizedTopOfBookV1 quote(std::uint64_t sequence) const {
    return {strategy.source,sequence,7,99,99+sequence,100+sequence,
            {2,1,20241128},98,99,2,4};
  }
  void submit_all(execution_projection::InMemoryExecutionV1& memory) const {
    using Status=execution_projection::InMemoryExecutionStatusV1;
    for (std::uint64_t seq=1;seq<=count;++seq) {
      std::array<std::uint8_t,strategy_sim::kQuoteMessagePayloadSizeV1> payload{};
      const auto message=strategy_sim::encode_quote_message_v1(
          200+seq,quote(seq),104+seq,payload);
      assert(message);
      const auto decoded=strategy_sim::decode_quote_message_v1(*message);
      assert(decoded && memory.try_quote(decoded->quote,decoded->evaluation_time_ns)==
             Status::MemoryApplied);
    }
    assert(memory.try_quote(quote(1),1000)==Status::Replay);
  }
};
} // namespace gtrader::test

#pragma once
#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <bit>

namespace gtrader::execution_projection {
namespace business {
using U=std::uint64_t;
enum class Op : U { Quote=1,Pair,Submit,Cancel,Report,Correction,Revoke,Close,Withdraw };
using Input=std::array<U,48>;
using Result=std::array<U,48>;
struct Row {
  Input input;
  Result result;
  bool operator==(const Row&) const=default;
};
std::vector<Row> header(const BusinessGroupConfigV1&);
struct Codec {
  static constexpr U domain=0x4d424731,schema=1,width=96;
  std::array<U,width> encode(const Input& i,const Result& r) const noexcept {
    std::array<U,width> words{};
    std::copy(i.begin(),i.end(),words.begin());
    std::copy(r.begin(),r.end(),words.begin()+i.size());
    return words;
  }
  bool decode(std::span<const U> w,Input& i,Result& r) const noexcept {
    if (w.size()!=width) return false;
    std::copy_n(w.begin(),i.size(),i.begin());
    std::copy_n(w.begin()+i.size(),r.size(),r.begin());
    return true;
  }
};
inline runtime::ReplayManifestV1 manifest(runtime::ReplayScopeV1 scope) {
  return {scope,Codec::domain,Codec::schema,1,scope.revision,scope.generation,scope.revision,0,false};
}
}

struct MemoryBusinessGroupV1::Event {
  business::Op op{};
  Word lane{},now{},peer{},id{};
  Quote book{};
  Word evaluated{},generation{};
  bool signal{};
  InternalPairV1 pair{};
  Fact fact{};
  Correction correction{};
  business::Input encode() const noexcept;
  static Event decode(const business::Input&) noexcept;
};

struct MemoryBusinessGroupV1::History {
  BusinessGroupConfigV1 config;
  std::vector<business::Row> rows;
  explicit History(BusinessGroupConfigV1 value):config(std::move(value)) {}
};

struct MemoryBusinessGroupV1::Writer {
  runtime::OwnerRecorderV1<business::Input,business::Result> recorder;
  std::atomic<bool> stop{};
  std::thread thread;
  runtime::ArchiveResultV1 result;
  Writer(runtime::ReplayScopeV1 scope,std::size_t capacity):recorder(scope,capacity) {}
  ~Writer() { join(); }
  void join() {
    stop.store(true,std::memory_order_release);
    if (thread.joinable()) thread.join();
  }
};

struct MemoryBusinessGroupV1::Partition {
  BusinessPartitionV1 cfg;
  Word root{},extra{},opened{},account{},instrument{},reports_source{},corrections_source{};
  Word prior_reserved{};
  std::int64_t prior_position{};
  strategy_sim::InMemoryQuoteEvaluatorV1 evaluator;
  trading_sim::PreallocatedRiskOmsV1 oms;
  contracts::ExecutionIntentV1 intent{};
  ems::RoutePlanV1 plan{};
  MemoryDispatchTimeV1 expiry{};
  Word quote{},reports{},corrections{};
  BusinessBalanceV1 view{};
  // Ordinal of each applied report and correction, in source order.
  Word report_capacity{};
  struct Fill { Word lots,price; };
  std::vector<Fill> active;
  runtime::FixedIndexV1<1> executions;
  explicit Partition(const BusinessPartitionV1& c)
      :cfg(c),evaluator(c.strategy,c.reference),
       oms(1,1,1,1,1,c.reservation,c.strategy.lots*(1+c.correction_capacity)+c.correction_capacity+1,1),
       report_capacity(c.strategy.lots*(1+c.correction_capacity)+2),
       active(report_capacity),executions(report_capacity) {}
};
} // namespace gtrader::execution_projection

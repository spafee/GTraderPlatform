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
struct Budget {
  U slots{},quotes{},fills{},corrections{},reports{},events{},bytes{},ceiling{};
  bool compute(const BusinessGroupConfigV1&);
};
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
  void encode(business::Input& zeroed) const noexcept;
  static Event decode(const business::Input&) noexcept;
};

struct MemoryBusinessGroupV1::History {
  BusinessGroupConfigV1 config;
  std::vector<business::Row> rows;
  // Owner-only high-water mark. Not logical size or a publication cursor.
  std::size_t warmed{};
  explicit History(BusinessGroupConfigV1 value):config(std::move(value)) {}
};

struct MemoryBusinessGroupV1::Writer {
  std::vector<business::Row> pins;
  // The append-only arena is reserved before publication, never relocated.
  const business::Row* first{};
  std::atomic<Word> published{};
  std::atomic<bool> stop{};
  std::thread thread;
  runtime::ArchiveResultV1 result;
  void publish(const std::vector<business::Row>& rows) {
    if (rows.size()==1) first=rows.data();
    published.store(rows.size(),std::memory_order_release);
  }
  ~Writer() { join(); }
  void join() {
    stop.store(true,std::memory_order_release);
    if (thread.joinable()) thread.join();
  }
};

struct MemoryBusinessGroupV1::Partition {
  struct Book {
    std::unique_ptr<trading_sim::PreallocatedRiskOmsV1> state;
    Word reserved{};
    std::int64_t position{};
  };
  const BusinessPartitionV1& cfg;
  Word order,plan_id,reservation;
  Word root{},extra{},opened{},account{},instrument{},reports_source{},corrections_source{};
  Word feed{},prior_reserved{},slot{UINT64_MAX};
  std::int64_t prior_position{};
  std::unique_ptr<strategy_sim::InMemoryQuoteEvaluatorV1> evaluator;
  std::shared_ptr<Book> book;
  trading_sim::PreallocatedRiskOmsV1& oms;
  ems::RoutePlanV1 plan{};
  Word quote{},reports{},corrections{},report_capacity{};
  BusinessBalanceV1 view{};
  bool had_fill{};
  Partition(const BusinessPartitionV1& binding,const BusinessPartitionV1& p,
            std::shared_ptr<Book> shared)
      :cfg(binding),order(p.order),plan_id(p.plan),reservation(p.reservation),
       book(std::move(shared)),oms(*book->state),
       report_capacity(p.strategy.lots*(1+p.correction_capacity)+2) {}
};
} // namespace gtrader::execution_projection

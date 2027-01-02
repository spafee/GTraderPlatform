#pragma once
#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <algorithm>
#include <bit>
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <mutex>
#include <span>

namespace gtrader::execution_projection {
namespace business {
using U=std::uint64_t;
enum class Op : U { Quote=1,Pair,Submit,Cancel,Report,Correction,Revoke,Close,Withdraw,
                    Amend,AmendAccepted,AmendRejected };
using Input=std::array<U,48>;
using Result=std::array<U,48>;
struct Row {
  Input input;
  Result result;
  bool operator==(const Row&) const=default;
};
// One owner appends to a preallocated directory. Only the archive worker
// compacts closed blocks. Readers never retain pointers across calls.
class HistoryRows final {
public:
  static constexpr std::size_t block_size=512;
private:
  // Cold compaction uses one temporary mask pair per confirmed row.
  struct Masks { U input,result; };
  using BlockMasks=std::array<Masks,block_size>;
  struct Packed {
    // A packed row needs at most 96 nonzero words and two masks.
    static_assert(block_size*(sizeof(Row)/sizeof(U)+2)<=UINT16_MAX);
    std::array<std::uint16_t,block_size> offsets;
    std::vector<U> words;
    Row read(std::size_t) const noexcept;
  };
  struct Block {
    std::unique_ptr<Row[]> raw;
    std::unique_ptr<Packed> image;
    std::atomic<const Packed*> published{};
    mutable std::atomic<std::size_t> readers{};
  };
  std::unique_ptr<Block[]> blocks_;
  std::size_t capacity_{},used_{},retired_{},warmed_{};
  std::atomic<U> reclaimed_{};
  std::size_t unused_rows_{};
  bool frozen_{};
public:
  static constexpr U mask_bytes=sizeof(BlockMasks);
  static constexpr U metadata=sizeof(Block)+2*sizeof(void*);
  void reserve(std::size_t capacity);
  std::size_t size() const noexcept { return used_; }
  std::size_t capacity() const noexcept { return capacity_; }
  bool empty() const noexcept { return !used_; }
  Row operator[](std::size_t i) const noexcept;
  Row back() const noexcept { return (*this)[used_-1]; }
  // Only the owner touches [used_,warmed_). These rows contain canonical
  // zeros and are invisible to readers until a successful append.
  void warm_next(std::size_t count) noexcept {
    if (frozen_) return;
    const auto end=used_+std::min(count,capacity_-used_);
    while (warmed_<end) {
      blocks_[warmed_/block_size].raw[warmed_%block_size]={};
      ++warmed_;
    }
  }
  // A prefaulted suffix may already be cold. Hint only initialized private
  // rows, looking up each block separately. freeze() releases unused blocks.
  void prefetch_next(std::size_t count) const noexcept {
#if defined(__GNUC__) || defined(__clang__)
    if (frozen_) return;
    const auto end=used_+std::min(count,warmed_-used_);
    for (auto i=used_;i<end;++i) {
      const auto& row=blocks_[i/block_size].raw[i%block_size];
      // The owner is idle and these rows are already initialized. Read
      // both ends as the row can straddle a page ignored by cache hints.
      (void)*static_cast<const volatile U*>(&row.input.front());
      (void)*static_cast<const volatile U*>(&row.result.back());
      const auto bytes=std::as_bytes(std::span{&row,1});
      for (std::size_t j=0;j<bytes.size();j+=64) __builtin_prefetch(bytes.data()+j,1);
      __builtin_prefetch(&bytes.back(),1); // The row need not be cache-line aligned.
    }
#else
    (void)count;
#endif
  }
  template<class Fill> bool append(Fill fill) {
    if (frozen_ || used_==capacity_) return false;
    auto& row=blocks_[used_/block_size].raw[used_%block_size];
    const auto end=warmed_;
    if (used_==end) row={};
    // A rejected or interrupted encoder must not leave partial contents
    // eligible for reuse as canonical padding.
    warmed_=used_;
    if (!fill(row)) return false;
    ++used_;
    warmed_=std::max(used_,end);
    return true;
  }
  void retire(std::size_t confirmed) noexcept;
  // Permanent owner stop only. An in-flight reader can see at most the
  // published prefix. No writer ever compacts an unpublished block.
  void freeze() noexcept;
  U unused_bytes() const noexcept { return unused_rows_*sizeof(Row); }
  U retained_bound(bool prefix_only=false) const noexcept;
  U reclaimed() const noexcept { return reclaimed_.load(std::memory_order_acquire); }
};
std::vector<Row> header(const BusinessGroupConfigV1&);
struct Budget {
  U slots{},quotes{},fills{},corrections{},reports{},events{},bytes{},ceiling{};
  U replay_owner_bytes{}; // Owner without the two retiring writer buffers.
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
  BusinessAmendmentV1 amendment{};
  void encode(business::Input& zeroed) const noexcept;
  static Event decode(const business::Input&) noexcept;
};

struct MemoryBusinessGroupV1::History {
  std::shared_ptr<const void> recovery_reservation;
  BusinessGroupConfigV1 config;
  business::HistoryRows rows;
  explicit History(BusinessGroupConfigV1 value):config(std::move(value)) {}
};

struct MemoryBusinessGroupV1::Writer {
  std::vector<business::Row> pins;
  // Publication never depends on the storage cursor.
  std::atomic<Word> published{};
  // Updated only by the cold verifier and authenticated return path.
  std::atomic<Word> receiver_ack{};
  std::shared_ptr<const ContinuousTradingV1::Evidence> evidence;
  std::shared_ptr<const ContinuousTradingV1::Evidence> proof() const {
    std::lock_guard lock(monitoring);
    return evidence;
  }
  struct Attempt {
    explicit Attempt(Word n):number(n) {}
    ArchiveProgress progress(const Writer&,const History&) const noexcept;
    const Word number;
    // Only this attempt's cold consumer writes the offered prefix.
    std::atomic<Word> offered{};
    std::filesystem::path primary_path;
    bool early_seal{};
    runtime::ArchiveDiagnosticV1 diagnostic;
    runtime::ArchiveResultV1 result;
    using PrimaryJoin=ContinuousTradingV1::Retirement::PrimaryJoin;
    std::atomic<PrimaryJoin::Phase> phase{};
    PrimaryJoin timing; // Cold writer only until join.
    runtime::AsyncArchiveWorkerV1 worker;
  };
  // Cold coordination only. The producer uses only published, never this lock.
  mutable std::mutex monitoring;
  std::shared_ptr<Attempt> active,replica;
  std::atomic_flag copying{};
  void launch(Attempt&,History&,const std::filesystem::path&,runtime::JournalCommitIoV1,
              bool mirror,std::optional<Word> through={},
              ContinuousTradingV1::Source::CopyTiming* timing=nullptr);
  std::shared_ptr<Attempt> snapshot(bool mirror=false) const {
    std::lock_guard lock(monitoring);
    return mirror ? replica : active;
  }
  void publish(const business::HistoryRows& rows) {
    published.store(rows.size(),std::memory_order_release);
  }
  ~Writer() {
    if (replica) replica->worker.request_stop();
    if (active) active->worker.join();
    if (replica) replica->worker.join();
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
  bool had_fill{},cancel_final{},amended_full{};
  Partition(const BusinessPartitionV1& binding,const BusinessPartitionV1& p,
            std::shared_ptr<Book> shared)
      :cfg(binding),order(p.order),plan_id(p.plan),reservation(p.reservation),
       book(std::move(shared)),oms(*book->state),
       report_capacity(p.strategy.lots*(1+p.correction_capacity)+2) {}
};
} // namespace gtrader::execution_projection

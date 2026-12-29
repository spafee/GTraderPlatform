#pragma once
#include <gtrader/execution_projection/memory_route_fact_v1.hpp>
#include <algorithm>
#include <gtrader/runtime/fixed_index_v1.hpp>
#include <array>
#include <bit>
#include <cstring>
#include <optional>
#include <vector>
#include <stdexcept>
#include <cmath>
#include <string_view>

namespace gtrader::execution_projection::offline {
using Text=std::string_view;
using U=std::uint64_t;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;

template<std::size_t N> Text read(const char (&field)[N]) {
  auto end=std::find(field,field+N,'\0');
  return end==field+N ? Text{} : Text(field,end-field);
}
template<std::size_t N> bool put(char (&field)[N],Text value) {
  if (value.empty() || value.size()>=N || value.find('\0')!=Text::npos) return false;
  std::copy(value.begin(),value.end(),field);
  field[value.size()]=0;
  return true;
}

// Callers validate NUL-free IDs. Keep the first byte of text in the low
// byte on every host. Zero there reserves a disjoint namespace for decimal
// IDs: equal width and server let FixedIndexV1 address a consecutive run
// by its last word, while width preserves every leading zero.
template<std::size_t N> std::array<U,N> native_id_key(Text id,char server=0) noexcept {
  static_assert(N>=2);
  std::array<U,N> k{};
  if (id.empty() || id.size()>=N*sizeof(U)) return k;
  const U host=static_cast<unsigned char>(server);
  if (id.size()<=18) {
    U number=0;
    std::size_t n=0;
    for (;n<id.size() && id[n]>='0' && id[n]<='9';++n)
      number=number*10+U(id[n]-'0');
    if (n==id.size()) {
      k.front()=(U(n)<<56)|(host<<48);
      k.back()=number;
      return k;
    }
  }
  if constexpr (std::endian::native==std::endian::little)
    std::memcpy(k.data(),id.data(),id.size());
  else
    for (std::size_t i=0;i<id.size();++i)
      k[i/8]|=U(static_cast<unsigned char>(id[i]))<<(8*(i%8));
  k.back()|=host<<56;
  return k;
}

// One owner, one order, one lifetime. Caller provides the independent
// source sequence and event identity only when consuming an emitted fact.
struct Stamp { U sequence,event; };
enum class Result { Emit,Duplicate,Pending,Frozen };
struct Update {
  Result result;
  Fact fact{};
};

// Retain a single immutable execution record per id across the whole
// binding. Reserve the worst case (one trade per lot) before admission,
// so a later order cannot consume room for an outstanding fill.
class ExecutionLedgerV1 {
public:
  struct Record {
    U order,lots,cumulative,event;
    std::int64_t ticks;
    U amendment{}; // Zero denotes original terms. Immutable across corrections.
    U effective{}; // Revisions never rewrite the original duplicate key or terms.
  };
private:
  runtime::FixedIndexV1<11> index_;
  std::optional<runtime::FixedIndexV1<11>::Key> last_status_;
  std::vector<Record> entries_;
  std::size_t reserved_{},used_{},statuses_{};
  static std::array<U,11> key(Text id) {
    auto k=native_id_key<11>(id);
    // Compare the leading bytes of prefixed ExecIDs in wire order, so
    // successive reports visit nearby AVL nodes. This permutation applies
    // to every key and leaves the final numeric sequence word untouched.
    auto prefix=std::bit_cast<std::array<unsigned char,sizeof(U)>>(k.front());
    std::reverse(prefix.begin(),prefix.end());
    k.front()=std::bit_cast<U>(prefix);
    return k;
  }
  static bool valid(Text id) {
    return !id.empty() && id.size()<=80 && id.find('\0')==Text::npos;
  }
public:
  explicit ExecutionLedgerV1(std::size_t fills,std::size_t statuses=0)
      :index_(fills>SIZE_MAX-statuses ? throw std::length_error("execution budget") : fills+statuses),entries_(fills),statuses_(statuses) {}
  std::size_t remaining() const { return entries_.size()-reserved_; }
  std::size_t status_room() const noexcept { return statuses_; }
  void warm_status_writer() noexcept {
    if (!statuses_) return;
    index_.warm_next();
    if (last_status_) {
      // Interleaved fills and statuses can leave the direct-address range.
      // Touch the previous status path during idle time. The volatile sink
      // keeps the reads observable, never authorizes a later ExecID.
      const volatile auto owner=index_.find(*last_status_).value_or(SIZE_MAX);
      (void)owner;
    }
  }
  bool reserve(U lots) {
    if (lots>remaining()) return false;
    reserved_+=lots;
    return true;
  }
  // Non-fill FIX reports share ExecID with fills, but cannot consume
  // their reserved capacity. A status belongs to just one order and state.
  bool status(Text id,std::size_t owner,std::size_t reserved=0) {
    if (!valid(id) || owner>SIZE_MAX-entries_.size()) return false;
    const auto k=key(id);
    const auto n=entries_.size()+owner;
    if (statuses_>reserved && index_.insert(k,n)) {
      last_status_=k;
      --statuses_;
      return true;
    }
    // Replays still have to match the original owner, even at capacity.
    return index_.find(k)==n;
  }
  const Record* find(Text id) const {
    if (!valid(id)) return nullptr;
    auto index=index_.find(key(id));
    return index && *index<used_ ? &entries_[*index] : nullptr;
  }
  bool revise(Text id,U order,U next,U total,U& filled) {
    if (!valid(id)) return false;
    auto index=index_.find(key(id));
    if (!index || *index>=used_) return false;
    auto& original=entries_[*index];
    if (original.order!=order || original.effective>filled ||
        next>total-(filled-original.effective)) return false;
    filled=filled-original.effective+next;
    original.effective=next;
    return true;
  }
  bool append(Text id,Record e) {
    if (!valid(id) || used_>=reserved_ || !index_.insert(key(id),used_)) return false;
    e.effective=e.lots;
    entries_[used_++]=e;
    return true;
  }
};

class OfflineOrderV1 {
  ExecutionLedgerV1* executions_{};
  U last_{},cancel_{},filled_{};
  bool accepted_{},rejected_{},cancelled_{},frozen_{};
  Update emit(Kind kind,Stamp stamp,U lots=0,std::int64_t ticks=0,U execution=0) {
    Fact f{0,kind,order_.plan,order_.quote_sequence,stamp.sequence,stamp.event,execution,
           kind==Kind::Cancelled ? cancel_ : 0,lots,ticks};
    if (stamp.sequence<=last_ || !valid_memory_route_fact_v1(f,scope_,0,stamp.sequence))
      return freeze();
    last_=stamp.sequence;
    return {Result::Emit,f};
  }
protected:
  MemoryScopeV1 scope_{};
  Fact order_{};
  double tick_{};
  char system_[81]{};
  bool begin(const MemoryScopeV1& s,const Fact& f,double tick,ExecutionLedgerV1& executions) {
    if (frozen_ || order_.event_id || !s.account_id || !s.venue_session_id ||
        !s.trading_day || !s.instrument_id || !s.tenant_id || !s.venue_id ||
        f.kind!=Kind::Submit || !valid_memory_route_fact_v1(f,s,0,0) ||
        f.lots>INT32_MAX || !std::isfinite(tick) || tick<=0 ||
        f.plan.limit_price_ticks>1'000'000'000 ||
        !std::isfinite(tick*f.plan.limit_price_ticks) || !executions.reserve(f.lots)) return false;
    executions_=&executions;
    scope_=s;
    order_=f;
    tick_=tick;
    return true;
  }
  bool request_cancel(const Fact& f) {
    if (!ready() || !accepted_ || cancelled_ || cancel_ || filled_==order_.lots ||
        f.kind!=Kind::CancelRequest || f.plan!=order_.plan ||
        f.quote_sequence!=order_.quote_sequence || !valid_memory_route_fact_v1(f,scope_,0,0))
      return false;
    cancel_=f.cancel_request_id;
    return true;
  }
  bool cancelling(Text id) const { return cancel_ && !cancelled_ && id==read(system_); }
  bool acknowledged() const { return accepted_; }
  bool ready() const { return order_.event_id && !frozen_; }
  U cancel_id() const { return cancel_; }
  U matched() const { return filled_; }
  bool revise(Text id,U next) {
    return ready() && accepted_ &&
        executions_->revise(id,order_.plan.order_id,next,order_.lots,filled_);
  }
  Update working(Text id,U cumulative,Stamp stamp) {
    // A cumulative notification cannot create an execution. Require
    // ordered fixtures, including every preceding individual trade.
    if (cumulative!=filled_ || cancelled_) return freeze();
    return accept(id,stamp);
  }
  Update accept(Text id,Stamp stamp) {
    if (!ready() || rejected_ || id.empty()) return freeze();
    if (accepted_) return id==read(system_) ? Update{Result::Duplicate} : freeze();
    if (!put(system_,id)) return freeze();
    accepted_=true;
    return emit(Kind::Accepted,stamp);
  }
  Update reject(Stamp stamp) {
    if (!ready() || accepted_) return freeze();
    if (rejected_) return {Result::Duplicate};
    rejected_=true;
    return emit(Kind::Rejected,stamp);
  }
  Update cancelled(Text id,U cumulative,Stamp stamp) {
    if (!ready() || !cancel_ || read(system_)!=id || cumulative!=filled_ ||
        filled_==order_.lots) return freeze();
    if (cancelled_) return {Result::Duplicate};
    cancelled_=true;
    return emit(Kind::Cancelled,stamp,order_.lots-filled_);
  }
  Update fill(Text id,Text trade,U lots,double price,Stamp stamp) {
    if (!ready() || !accepted_ || id!=read(system_) || trade.empty() || !lots)
      return freeze();
    const double units=price/tick_;
    if (!(units>=0.5 && units<=1'000'000'000.5) ||
        std::abs(units-std::round(units))>0.000001) return freeze();
    return fill_ticks(id,trade,lots,std::llround(units),stamp);
  }
  Update fill_ticks(Text id,Text trade,U lots,std::int64_t ticks,Stamp stamp,U cumulative=0,U amendment=0) {
    if (!ready() || !accepted_ || id!=read(system_) || trade.empty() || !lots ||
        ticks<=0 || ticks>1'000'000'000) return freeze();
    // A replayed fill must match the cumulative quantity at the original
    // execution, even if more fills have already arrived for the order.
    if (auto e=executions_->find(trade)) {
      return e->order==order_.plan.order_id && e->lots==lots && e->ticks==ticks &&
             (!cumulative || cumulative==e->cumulative) ? Update{Result::Duplicate} : freeze();
    }
    if (lots>order_.lots-filled_ || (cumulative && cumulative!=filled_+lots) ||
        !executions_->append(trade,{order_.plan.order_id,lots,filled_+lots,stamp.event,ticks,amendment}))
      return freeze();
    filled_+=lots;
    // The ledger retains the original id to internal event mapping.
    return emit(Kind::Fill,stamp,lots,ticks,stamp.event);
  }
public:
  OfflineOrderV1()=default;
  OfflineOrderV1(const OfflineOrderV1&)=delete;
  OfflineOrderV1& operator=(const OfflineOrderV1&)=delete;
  Update freeze() { frozen_=true; return {Result::Frozen}; }
  bool frozen() const { return frozen_; }
};
}

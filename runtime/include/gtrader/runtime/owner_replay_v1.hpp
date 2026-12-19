#pragma once

#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>
#include <gtrader/runtime/event_envelope.hpp>

#include <algorithm>
#include <map>
#include <thread>
#include <type_traits>
#include <span>
#include <string_view>
#include <tuple>
#include <vector>

namespace gtrader::runtime {

// One owner generation. The application pins code, configuration, initial
// state, reference data and seeds under a nonzero scenario revision.
struct ReplayScopeV1 {
  std::uint64_t tenant{},partition{},generation{},revision{};
  constexpr bool operator==(const ReplayScopeV1&) const = default;
  constexpr bool valid() const noexcept { return tenant && partition && generation && revision; }
};

struct ReplayCutV1 {
  ReplayScopeV1 scope{};
  std::uint64_t attempted{},first_loss{};
};

// Logical record only. Payload schema and comparison belong to the domain.
// Expected observations never enter the transition callback.
template<class Input,class Observation> struct OwnerRecordV1 {
  ReplayScopeV1 scope{};
  EventEnvelopeV1 event{};
  std::uint64_t ordinal{},source_ns{},owner_ns{};
  Input input{};
  Observation expected{};
  std::uint32_t version{1};
};

struct BusinessClockV1 {
  const void* context;
  std::uint64_t (*read)(const void*) noexcept;
  std::uint64_t now_ns() const noexcept { return read(context); }
};

// Construct on the owner before entering the loop. One dedicated consumer
// drains to its own archive. Inspect cut only on the owner or after join.
template<class Input,class Observation> class OwnerRecorderV1 {
  using Record=OwnerRecordV1<Input,Observation>;
  static_assert(std::is_trivially_copyable_v<Record>);
  BoundedSpscQueueV1<Record> queue_;
  ReplayCutV1 cut_;
  const std::thread::id owner_=std::this_thread::get_id();
public:
  OwnerRecorderV1(ReplayScopeV1 scope,std::size_t capacity):queue_(capacity),cut_{scope} {
    if (!scope.valid() || queue_.bind_producer()!=QueueStatusV1::Ok) cut_.first_loss=1;
  }
  [[nodiscard]] bool record(EventEnvelopeV1 event,std::uint64_t source_ns,
      std::uint64_t owner_ns,Input input,Observation observed) noexcept {
    if (owner_!=std::this_thread::get_id()) return false;
    if (cut_.attempted==UINT64_MAX) {
      cut_.first_loss=cut_.first_loss ? cut_.first_loss : UINT64_MAX;
      return false;
    }
    const auto n=++cut_.attempted;
    if (cut_.first_loss) return false;
    if (queue_.try_emplace(Record{cut_.scope,event,n,source_ns,owner_ns,input,observed})
        ==QueueStatusV1::Ok) return true;
    cut_.first_loss=n;
    return false;
  }
  [[nodiscard]] ReplayCutV1 cut() const noexcept { return cut_; }
  [[nodiscard]] bool bind_archive() noexcept {
    return queue_.bind_consumer()==QueueStatusV1::Ok;
  }
  [[nodiscard]] auto take() noexcept { return queue_.try_take(); }
};

struct ReplayDifferenceV1 {
  std::uint64_t ordinal{};
  std::string_view field{}; // stable field names supplied by the comparator
  explicit operator bool() const noexcept { return !field.empty(); }
};

// Offline only. Own the checked copy so callers cannot mutate the suffix
// between steps. A step dispatches one delivery, including duplicates.
template<class Input,class Observation> class OwnerReplayV1 {
  using Record=OwnerRecordV1<Input,Observation>;
  std::vector<Record> rows_;
  std::vector<bool> duplicate_;
  std::size_t next_{};
  std::uint64_t now_{};
  ReplayDifferenceV1 error_{};

  ReplayDifferenceV1 validate(ReplayScopeV1 requested,ReplayCutV1 cut) {
    if (!requested.valid() || requested!=cut.scope) return {1,"scope"};
    if (cut.first_loss) return {cut.first_loss,"loss"};
    if (!cut.attempted || rows_.size()!=cut.attempted)
      return {std::min<std::uint64_t>(rows_.size(),cut.attempted)+1,"coverage"};
    using Key=std::tuple<std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t>;
    std::map<Key,std::size_t> seen;
    for (std::size_t i=0;i<rows_.size();++i) {
      const auto& r=rows_[i];
      const auto& e=r.event;
      if (r.version!=1) return {i+1,"version"};
      if (r.scope!=requested || !e.valid() || e.tenant_id!=requested.tenant ||
          e.partition_key!=requested.partition) return {i+1,"envelope"};
      if (r.ordinal!=i+1) return {i+1,"ordinal"};
      if (i && r.owner_ns<rows_[i-1].owner_ns) return {i+1,"owner_ns"};
      const auto id=identity_of(e);
      auto [it,fresh]=seen.emplace(Key{id.tenant_id,id.producer_id,id.partition_key,id.event_id},i);
      if (!fresh) {
        const auto& prior=rows_[it->second];
        if (prior.event.producer_sequence!=e.producer_sequence ||
            prior.event.correlation_id!=e.correlation_id ||
            prior.event.causation_id!=e.causation_id || prior.source_ns!=r.source_ns ||
            !(prior.input==r.input)) return {i+1,"identity"};
      }
      duplicate_.push_back(!fresh);
    }
    return {};
  }
public:
  OwnerReplayV1(ReplayScopeV1 requested,ReplayCutV1 cut,std::span<const Record> rows)
      :rows_(rows.begin(),rows.end()) { error_=validate(requested,cut); }
  OwnerReplayV1(const OwnerReplayV1&)=delete;
  OwnerReplayV1& operator=(const OwnerReplayV1&)=delete;
  [[nodiscard]] ReplayDifferenceV1 difference() const noexcept { return error_; }
  [[nodiscard]] bool complete() const noexcept { return !error_ && next_==rows_.size(); }
  [[nodiscard]] BusinessClockV1 clock() const noexcept {
    return {this,[](const void* p) noexcept { return static_cast<const OwnerReplayV1*>(p)->now_; }};
  }
  // Call with a fresh isolated domain instance. Observe duplicates without
  // dispatching a second business transition.
  template<class Domain> bool step(Domain& domain) {
    if (error_ || complete()) return false;
    const auto& r=rows_[next_];
    now_=r.owner_ns;
    error_={r.ordinal,"transition"};
    if (!duplicate_[next_] && !domain.apply(r.event,r.input,clock())) return false;
    const std::string_view field=domain.compare(r.expected);
    if (!field.empty()) {
      error_.field=field;
      return false;
    }
    error_={};
    ++next_;
    return true;
  }
  // Reconstruct the state preceding a one-based ordinal from the pinned
  // initial state. Never skip transitions to seek, even at equal times.
  template<class Domain> bool warm_to(Domain& domain,std::uint64_t ordinal) {
    if (error_ || ordinal<=next_ || ordinal>rows_.size()) return false;
    while (next_+1<ordinal) if (!step(domain)) return false;
    return true;
  }
  // Caller controls pacing. Zero speed pauses. Elapsed is relative to
  // the first record. Integer division rounds deadlines up without overflow.
  template<class Domain> void advance(Domain& domain,std::uint64_t elapsed_ns,
                                      std::uint32_t speed=1) {
    if (!speed) return;
    while (!error_ && !complete()) {
      const auto delta=rows_[next_].owner_ns-rows_.front().owner_ns;
      if (delta/speed+(delta%speed!=0)>elapsed_ns || !step(domain)) return;
    }
  }
};

} // namespace gtrader::runtime

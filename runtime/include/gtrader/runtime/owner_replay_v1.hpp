#pragma once

#include <gtrader/runtime/bounded_spsc_queue_v1.hpp>
#include <gtrader/runtime/event_envelope.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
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

// Immutable domain revisions resolved by the application. Zero is a valid
// seed. Fault experiments must never be opened as exact reproductions.
struct ReplayManifestV1 {
  ReplayScopeV1 scope{};
  std::uint64_t domain{},schema{},code{},configuration{},initial{},references{},seed{};
  bool experiment{};
  bool operator==(const ReplayManifestV1&) const=default;
  bool valid() const noexcept {
    return scope.valid() && domain && schema && code && configuration && initial && references;
  }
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
  // Capture once per owner turn. Production timers and simulated timers
  // use the same clock interface, never a playback speed multiplier.
  static BusinessClockV1 steady() noexcept {
    return {nullptr,[](const void*) noexcept {
      using namespace std::chrono;
      return static_cast<std::uint64_t>(duration_cast<nanoseconds>(
          steady_clock::now().time_since_epoch()).count());
    }};
  }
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
  std::atomic<bool> wrong_owner_{false};
  static_assert(std::atomic<bool>::is_always_lock_free);
  const std::thread::id owner_=std::this_thread::get_id();
public:
  OwnerRecorderV1(ReplayScopeV1 scope,std::size_t capacity):queue_(capacity),cut_{scope} {
    if (!scope.valid() || queue_.bind_producer()!=QueueStatusV1::Ok) cut_.first_loss=1;
  }
  [[nodiscard]] bool record(EventEnvelopeV1 event,std::uint64_t source_ns,
      std::uint64_t owner_ns,Input input,Observation observed) noexcept {
    if (owner_!=std::this_thread::get_id()) {
      wrong_owner_.store(true,std::memory_order_relaxed);
      return false;
    }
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
  // Immutable after construction. The owner may still be advancing the cut.
  [[nodiscard]] ReplayScopeV1 scope() const noexcept { return cut_.scope; }
  [[nodiscard]] ReplayCutV1 cut() const noexcept {
    auto result=cut_;
    if (wrong_owner_.load(std::memory_order_relaxed)) result.first_loss=1;
    return result;
  }
  [[nodiscard]] bool on_owner_thread() const noexcept {
    return owner_==std::this_thread::get_id();
  }
  void warm_producer(std::size_t count) const noexcept { queue_.warm_producer(count); }
  [[nodiscard]] std::size_t pending() const noexcept { return queue_.pending(); }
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

template<class Input,class Observation> class ReplaySourceV1;

// Offline only. Own the checked copy so callers cannot mutate the suffix
// between steps. A step dispatches one delivery, including duplicates.
template<class Input,class Observation> class OwnerReplayV1 {
  template<class,class,class> friend class ReplaySnapshotSessionV1;
  using Record=OwnerRecordV1<Input,Observation>;
  std::vector<Record> rows_;
  std::vector<bool> duplicate_;
  std::size_t next_{};
  std::uint64_t now_{};
  ReplayDifferenceV1 error_{};

  ReplayDifferenceV1 validate(ReplayScopeV1 requested,ReplayCutV1 cut) {
    if (!requested.valid() || requested!=cut.scope) return {1,"scope"};
    if (cut.first_loss) return {cut.first_loss,"loss"};
    if (!cut.attempted) return {1,"coverage"};
    using Key=std::tuple<std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t>;
    std::map<Key,std::size_t> seen;
    // Source order may differ from the order of consumption. A given
    // source slot must still correspond to a single logical identity.
    std::map<std::pair<std::uint64_t,std::uint64_t>,std::uint64_t> source;
    for (std::size_t i=0;i<rows_.size();++i) {
      if (i>=cut.attempted) return {i+1,"coverage"};
      const auto& r=rows_[i];
      const auto& e=r.event;
      if (r.version!=1) return {i+1,"version"};
      if (r.scope!=requested || !e.valid() || e.tenant_id!=requested.tenant ||
          e.partition_key!=requested.partition) return {i+1,"envelope"};
      if (r.ordinal!=i+1) return {i+1,"ordinal"};
      if (i && r.owner_ns<rows_[i-1].owner_ns) return {i+1,"owner_ns"};
      if constexpr (requires { r.input.matches_source(e,r.source_ns); }) {
        if (!r.input.matches_source(e,r.source_ns)) return {i+1,"source"};
      }
      const auto id=identity_of(e);
      const auto slot=std::pair{e.producer_id,e.producer_sequence};
      const auto [origin,inserted]=source.emplace(slot,e.event_id);
      if (!inserted && origin->second!=e.event_id) return {i+1,"producer_sequence"};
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
    if (rows_.size()<cut.attempted) return {rows_.size()+1,"coverage"};
    return {};
  }
public:
  // Exact replay of a sealed archive. Include replay_source_v1.hpp.
  OwnerReplayV1(ReplayManifestV1 requested,const ReplaySourceV1<Input,Observation>& source);
  // Low-level rows have no archive provenance. The caller owns verification.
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
    if (duplicate_[next_]) {
      // A later redelivery can advance time or emit a Replay observation.
      // Never accept an old observation simply because the event was seen.
      error_.field="duplicate";
      if constexpr (requires { domain.duplicate(r.event,r.input,clock()); }) {
        if (!domain.duplicate(r.event,r.input,clock())) return false;
      } else return false;
    } else if (!domain.apply(r.event,r.input,clock())) return false;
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

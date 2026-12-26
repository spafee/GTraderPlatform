#pragma once

#include <gtrader/runtime/replay_source_v1.hpp>

#include <cstdint>
#include <map>
#include <iterator>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <vector>

namespace gtrader::runtime {

// A logical identity may be delivered repeatedly. The owner generation
// and one-based local ordinal identify an exact delivery of that event.
struct ReplayDeliveryV1 {
  EventIdentityV1 identity{};
  std::uint64_t generation{},ordinal{};
  bool operator==(const ReplayDeliveryV1&) const=default;
};

// Recorded at the join, never reconstructed by sorting clocks or sequences.
// A nonzero envelope causation_id requires an explicit earlier delivery.
struct ReplayJoinTurnV1 {
  std::uint64_t order{};
  ReplayDeliveryV1 delivery{};
  std::optional<ReplayDeliveryV1> cause{};
};

template<class Input,class Observation> struct ReplayPartitionV1 {
  ReplayScopeV1 requested{};
  ReplayCutV1 cut{};
  std::span<const OwnerRecordV1<Input,Observation>> rows{};
};

struct ReplayJoinDifferenceV1 {
  std::uint64_t order{},partition{},ordinal{};
  std::string_view field{};
  explicit operator bool() const noexcept { return !field.empty(); }
};

// Supplied independently of the two archives. An offline join does not
// grant ownership. A transition binds both scopes, the complete predecessor
// cut and the exact first successor turn in the trusted join log.
struct ReplayHandoffV1 {
  ReplayScopeV1 predecessor{},successor{};
  std::uint64_t through{},first_turn{};
};

// Offline, one tenant. Multiple runs of one partition require a complete
// handoff chain. Without these records the single-run rule holds. The caller
// supplies the required partition set, independent cuts and trusted join log.
// This closed interval cannot infer an external cause or a generation handoff.
// Each owner's clock remains local. Structural errors reject the entire plan
// before any domain callback. Ordinary output differences stop on that turn.
template<class Input,class Observation> class ReplayJoinV1 {
  using U=std::uint64_t;
  using Partition=ReplayPartitionV1<Input,Observation>;
  using Run=std::pair<U,U>; // partition, generation
  std::map<Run,OwnerReplayV1<Input,Observation>> owners_;
  std::vector<ReplayDeliveryV1> plan_;
  std::size_t next_{};
  ReplayJoinDifferenceV1 error_{};

  ReplayJoinDifferenceV1 prepare(std::span<const Partition> partitions,
                                 std::span<const ReplayJoinTurnV1> turns,
               std::span<const ReplayHandoffV1> handoffs={}) {
    if (partitions.size()<2) return {0,0,0,"partitions"};
    struct Cursor {
      const Partition& source;
      U consumed{};
    };
    std::map<Run,Cursor> cursors;
    std::map<U,U> first;
    std::map<Run,const ReplayHandoffV1*> incoming;
    for (const auto& p:partitions) {
      const auto key=p.requested.partition;
      if (p.requested.tenant!=partitions.front().requested.tenant ||
          !cursors.emplace(Run{key,p.requested.generation},Cursor{p}).second) return {0,key,0,"partition"};
      auto& start=first.try_emplace(key,p.requested.generation).first->second;
      if (start>p.requested.generation) start=p.requested.generation;
      auto& owner=owners_.try_emplace(Run{key,p.requested.generation},p.requested,p.cut,p.rows).first->second;
      if (const auto issue=owner.difference()) return {0,key,issue.ordinal,issue.field};
    }

    for (const auto& link:handoffs) {
      const U k=link.predecessor.partition;
      const auto a=cursors.find({k,link.predecessor.generation});
      const auto b=cursors.find({k,link.successor.generation});
      if (a==cursors.end() || b==cursors.end() || std::next(a)!=b ||
          a->second.source.requested!=link.predecessor || b->second.source.requested!=link.successor ||
          a->second.source.cut.attempted!=link.through || !link.first_turn ||
          !incoming.emplace(b->first,&link).second) return {0,k,0,"handoff"};
    }
    if (incoming.size()!=cursors.size()-first.size()) return {0,0,0,"handoff"};

    // The same child event cannot change its causal parent on redelivery.
    // An event cannot be applied again by another owner generation.
    std::map<std::tuple<U,U,U>,U> generations,slots;
    std::map<std::tuple<U,U,U>,std::optional<ReplayDeliveryV1>> parents;
    for (const auto& turn:turns) {
      const auto& delivery=turn.delivery;
      const auto& id=delivery.identity;
      const auto reject=[&](std::string_view field) {
        return ReplayJoinDifferenceV1{plan_.size()+1,id.partition_key,delivery.ordinal,field};
      };
      if (turn.order!=plan_.size()+1) return reject("join_order");
      if (!first.contains(id.partition_key)) return reject("partition");
      const auto found=cursors.find({id.partition_key,delivery.generation});
      if (found==cursors.end()) return reject("delivery");
      if (!found->second.consumed && delivery.generation!=first.at(id.partition_key)) {
        const auto& link=*incoming.at(found->first);
        if (turn.order!=link.first_turn ||
            cursors.at({id.partition_key,link.predecessor.generation}).consumed!=link.through)
          return reject("handoff_order");
      }
      auto& cursor=found->second;
      const auto& p=cursor.source;
      if (delivery.generation!=p.requested.generation || delivery.ordinal!=cursor.consumed+1 ||
          cursor.consumed>=p.rows.size()) return reject("delivery");
      const auto& event=p.rows[cursor.consumed].event;
      if (identity_of(event)!=id) return reject("identity");
      if (static_cast<bool>(event.causation_id)!=turn.cause.has_value())
        return reject("causation_id");
      if (turn.cause) {
        const auto& parent=*turn.cause;
        const auto prior=cursors.find({parent.identity.partition_key,parent.generation});
        if (prior==cursors.end() && first.contains(parent.identity.partition_key)) return reject("cause_identity");
        if (prior==cursors.end() || !parent.ordinal || parent.ordinal>prior->second.consumed)
          return reject("cause_order");
        const auto& origin=prior->second.source;
        if (parent.generation!=origin.requested.generation ||
            parent.identity.event_id!=event.causation_id ||
            parent.identity!=identity_of(origin.rows[parent.ordinal-1].event))
          return reject("cause_identity");
      }
      const auto key=std::tuple{id.partition_key,id.producer_id,id.event_id};
      if (!handoffs.empty()) {
        const auto slot=std::tuple{id.partition_key,id.producer_id,event.producer_sequence};
        if (generations.emplace(key,delivery.generation).first->second!=delivery.generation ||
            slots.emplace(slot,delivery.generation).first->second!=delivery.generation)
          return reject("handoff_identity");
      }
      const auto [it,fresh]=parents.emplace(key,turn.cause);
      if (!fresh && it->second!=turn.cause) return reject("cause_changed");
      ++cursor.consumed;
      plan_.push_back(delivery);
    }
    for (const auto& [partition,cursor]:cursors) {
      if (cursor.consumed!=cursor.source.cut.attempted)
        return {plan_.size()+1,partition.first,cursor.consumed+1,"join_coverage"};
    }
    return {};
  }

public:
  // Each independently requested manifest pins one closed run. Validate
  // the entire set before admitting any partition to the ordinary join.
  ReplayJoinV1(std::span<const ReplayManifestV1> requested,
               std::span<const ReplaySourceV1<Input,Observation>> sources,
               std::span<const ReplayJoinTurnV1> turns,
               std::span<const ReplayHandoffV1> handoffs={}) {
    if (requested.size()!=sources.size()) {
      error_={0,0,0,"partitions"};
      return;
    }
    std::vector<Partition> partitions;
    partitions.reserve(sources.size());
    for (std::size_t i=0;i<sources.size();++i) {
      const auto& source=sources[i];
      const auto scope=requested[i].scope;
      if (!source.matches_exact(requested[i])) {
        error_={0,scope.partition,1,"manifest"};
        return;
      }
      partitions.push_back({scope,source.cut(),source.records()});
    }
    error_=prepare(partitions,turns,handoffs);
  }

  // Low-level rows permit deliberate experiments without archive provenance.
  ReplayJoinV1(std::span<const Partition> partitions,std::span<const ReplayJoinTurnV1> turns,
               std::span<const ReplayHandoffV1> handoffs={}) {
    error_=prepare(partitions,turns,handoffs);
  }
  ReplayJoinV1(const ReplayJoinV1&)=delete;
  ReplayJoinV1& operator=(const ReplayJoinV1&)=delete;
  [[nodiscard]] ReplayJoinDifferenceV1 difference() const noexcept { return error_; }
  [[nodiscard]] bool complete() const noexcept { return !error_ && next_==plan_.size(); }
  // A shared isolated domain can route apply/duplicate by envelope.partition_key.
  template<class Domain> bool step(Domain& domain) {
    if (error_ || complete()) return false;
    const auto& d=plan_[next_];
    error_={next_+1,d.identity.partition_key,d.ordinal,"transition"};
    auto& owner=owners_.at({d.identity.partition_key,d.generation});
    if (!owner.step(domain)) {
      if (const auto issue=owner.difference()) error_.field=issue.field;
      return false;
    }
    ++next_;
    error_={};
    return true;
  }
};

} // namespace gtrader::runtime

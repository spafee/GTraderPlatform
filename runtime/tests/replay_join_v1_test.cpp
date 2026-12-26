#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/runtime/replay_join_v1.hpp>

#include <array>
#include <cassert>
#include <utility>

namespace {
using namespace gtrader::runtime;
using U=std::uint64_t;
struct View {
  U time{};
  int net{};
  bool duplicate{};
};
using Row=OwnerRecordV1<int,View>;
using Partition=ReplayPartitionV1<int,View>;
using Join=ReplayJoinV1<int,View>;
constexpr ReplayScopeV1 left{1,7,12,6},right{1,8,18,6};

struct Domain {
  View state{};
  unsigned applied{},repeated{};
  bool apply(EventEnvelopeV1,int lots,BusinessClockV1 clock) {
    ++applied;
    state={clock.now_ns(),state.net+lots,false};
    return true;
  }
  bool duplicate(EventEnvelopeV1,int,BusinessClockV1 clock) {
    ++repeated;
    state={clock.now_ns(),state.net,true};
    return true;
  }
  std::string_view compare(View expected) const {
    if (state.time!=expected.time) return "time";
    if (state.net!=expected.net) return "net";
    if (state.duplicate!=expected.duplicate) return "duplicate";
    return {};
  }
};

ReplayDeliveryV1 ref(const Row& row) {
  return {identity_of(row.event),row.scope.generation,row.ordinal};
}

void exercise(bool right_first) {
  // The two roots have the same event ID and owner time. The causal links
  // cross partitions in both directions. Repeats advance their local clock.
  const EventEnvelopeV1 a{1,1,7,30,1,5,0,1},b{1,1,8,40,1,5,0,1};
  const EventEnvelopeV1 c{2,1,8,40,2,5,1,1},d{2,1,7,30,2,5,2,1};
  std::array source_a{
      Row{left,a,1,90,100,4,{100,right_first ? 2 : 4,false}},
      Row{left,a,2,90,150,4,{150,5,true}},
      Row{left,d,3,120,170,5,{170,10,false}}};
  std::array source_b{
      Row{right,b,1,80,100,-2,{100,right_first ? -2 : 2,false}},
      Row{right,c,2,85,109,3,{109,5,false}},
      Row{right,c,3,85,111,3,{111,10,true}}};
  std::array partitions{Partition{left,{left,3,0},source_a},
                        Partition{right,{right,3,0},source_b}};
  std::array turns{
      ReplayJoinTurnV1{1,ref(source_a[0])},
      ReplayJoinTurnV1{2,ref(source_b[0])},
      ReplayJoinTurnV1{3,ref(source_b[1]),ref(source_a[0])},
      ReplayJoinTurnV1{4,ref(source_a[1])},
      ReplayJoinTurnV1{5,ref(source_a[2]),ref(source_b[1])},
      ReplayJoinTurnV1{6,ref(source_b[2]),ref(source_a[0])}};
  if (right_first) std::swap(turns[0].delivery,turns[1].delivery);
  Join replay(partitions,turns);
  // The source buffers may be reused immediately after validation.
  const auto original=turns.front();
  turns.front()={};
  source_a[0].input=0;
  Domain observed;
  assert(replay.step(observed) && observed.state.net==(right_first ? -2 : 4));
  assert(replay.step(observed) && observed.state.net==2);
  while (replay.step(observed)) {}
  assert(replay.complete() && observed.applied==4 && observed.repeated==2);
  assert(observed.state.net==10 && observed.state.time==111);
  source_a[0].input=4;
  turns.front()=original;

  // A different legal merge can have the same final net. Keep the recorded
  // observations to prove detection at the first differing turn.
  auto swapped=turns;
  std::swap(swapped[0].delivery,swapped[1].delivery);
  Domain diverged;
  Join other(partitions,swapped);
  assert(!other.step(diverged) && !other.step(diverged));
  const auto diff=other.difference();
  assert(diff.order==1 && diff.ordinal==1 && diff.field=="net");
  assert(diff.partition==swapped[0].delivery.identity.partition_key && diverged.applied==1);

  const auto reject=[&](std::span<const ReplayJoinTurnV1> plan,std::string_view field) {
    Join bad(partitions,plan);
    Domain untouched;
    assert(!bad.step(untouched) && !bad.complete() && bad.difference().field==field);
    assert(!untouched.applied && !untouched.repeated);
    return bad.difference();
  };
  auto bad=turns;
  bad[5].order=5;
  assert(reject(bad,"join_order").order==6);
  bad=turns;
  bad[5].delivery.generation++;
  reject(bad,"delivery");
  bad=turns;
  bad[5].delivery.ordinal--;
  reject(bad,"delivery");
  bad=turns;
  bad[5].delivery.identity.producer_id++;
  reject(bad,"identity");
  bad=turns;
  bad[5].cause.reset();
  reject(bad,"causation_id");
  bad=turns;
  bad[5].cause=ref(source_b[0]); // Same scalar causation_id, different parent.
  reject(bad,"cause_changed");
  bad=turns;
  ++bad[2].cause->identity.tenant_id;
  reject(bad,"cause_identity");
  bad=turns;
  ++bad[2].cause->identity.producer_id;
  reject(bad,"cause_identity");
  bad=turns;
  ++bad[2].cause->generation;
  reject(bad,"cause_identity");
  bad=turns;
  ++bad[2].cause->identity.event_id;
  reject(bad,"cause_identity");
  bad=turns;
  bad[2].cause=ref(source_a[1]); // The named repeated delivery is still in the future.
  reject(bad,"cause_order");
  const auto missing=reject(std::span{turns}.first(5),"join_coverage");
  assert(missing.order==6 && missing.partition==8 && missing.ordinal==3);

  source_b[2].owner_ns=105;
  reject(turns,"owner_ns");
  source_b[2].owner_ns=111;
  source_b[2].input=1;
  reject(turns,"identity");
  source_b[2].input=3;
  partitions[1].rows=std::span{source_b}.first(2);
  const auto local=reject(turns,"coverage");
  assert(local.order==0 && local.partition==8 && local.ordinal==3);
  partitions[1].rows=source_b;
  partitions[1].cut.first_loss=2;
  reject(turns,"loss");
  partitions[1].cut.first_loss=0;
  partitions[1].requested.generation++;
  reject(turns,"scope");
  partitions[1]=partitions[0];
  reject(turns,"partition");
}
void handoff() {
  const ReplayScopeV1 next{1,7,13,9};
  std::array a{Row{left,{1,1,7,30,1},1,0,10,4,{10,4,false}}};
  std::array b{Row{right,{2,1,8,31,1,0,1},1,0,20,3,{20,7,false}}};
  std::array c{Row{next,{3,1,7,30,2,0,1},1,0,5,2,{5,9,false}}};
  std::array runs{Partition{next,{next,1,0},c},Partition{left,{left,1,0},a},
                  Partition{right,{right,1,0},b}};
  std::array plan{ReplayJoinTurnV1{1,ref(a[0])},ReplayJoinTurnV1{2,ref(b[0]),ref(a[0])},
                  ReplayJoinTurnV1{3,ref(c[0]),ref(a[0])}};
  std::array links{ReplayHandoffV1{left,next,1,3}};
  Domain d;
  Join good(runs,plan,links);
  while (good.step(d)) {}
  assert(good.complete() && d.applied==3 && d.state.net==9);
  auto refuse=[&](std::span<const ReplayHandoffV1> log,std::string_view field) {
    Domain untouched;
    Join bad(runs,plan,log);
    assert(bad.difference().field==field && !bad.step(untouched) && !untouched.applied);
  };
  refuse({},"handoff");
  auto stale=links;
  stale.front().successor.revision++;
  refuse(stale,"handoff");
  stale=links;
  stale.front().through++;
  refuse(stale,"handoff");
  stale=links;
  --stale.front().first_turn;
  refuse(stale,"handoff_order");
  c[0].event.producer_sequence=1;
  refuse(links,"handoff_identity");
  c[0].event.producer_sequence=2;
  c[0].event.event_id=1;
  plan[2].delivery=ref(c[0]);
  refuse(links,"handoff_identity");
}
} // namespace

int main() {
  handoff();
  exercise(false);
  exercise(true);
}

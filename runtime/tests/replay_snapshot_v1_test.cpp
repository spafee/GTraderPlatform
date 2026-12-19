#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/runtime/replay_snapshot_v1.hpp>

#include <array>
#include <cassert>
#include <type_traits>

namespace {
using namespace gtrader::runtime;
using U=std::uint64_t;
enum class Action { Open,Fill,Timer,Cancelled };
struct Input {
  Action action{};
  U lots{};
  bool operator==(const Input&) const=default;
};
struct View {
  U now{},position{},working{},cancel_requested{};
  bool repeated{};
  bool operator==(const View&) const=default;
};
struct Order {
  struct State {
    View view{};
    U deadline{},timeout{};
    bool operator==(const State&) const=default;
  };
  State current;
  // Test instrumentation is outside the state being checkpointed.
  static inline unsigned applied{},duplicates{};
  static inline bool drop_timer{};

  Order(ReplayManifestV1,State initial):current(initial) {
    if (drop_timer) current.deadline=0;
  }
  State state() const { return current; }
  bool apply(EventEnvelopeV1,Input input,BusinessClockV1 clock) {
    ++applied;
    auto& v=current.view;
    v.now=clock.now_ns();
    v.repeated=false;
    switch (input.action) {
    case Action::Open:
      v.working=input.lots;
      current.deadline=v.now+current.timeout;
      break;
    case Action::Fill:
      if (input.lots>v.working) return false;
      v.position+=input.lots;
      v.working-=input.lots;
      break;
    case Action::Timer:
      if (current.deadline && v.now>=current.deadline) v.cancel_requested=v.working;
      break;
    case Action::Cancelled:
      if (!v.cancel_requested || v.working!=input.lots) return false;
      v.working=0;
      break;
    }
    return true;
  }
  bool duplicate(EventEnvelopeV1,Input,BusinessClockV1 clock) {
    ++duplicates;
    current.view.now=clock.now_ns();
    current.view.repeated=true;
    return true;
  }
  std::string_view compare(View expected) const {
    return current.view==expected ? "" : "order";
  }
};

using Row=OwnerRecordV1<Input,View>;
using Session=ReplaySnapshotSessionV1<Input,View,Order>;
static_assert(!std::is_default_constructible_v<Session::Snapshot>);
constexpr ReplayScopeV1 scope{1,7,42,4};
constexpr ReplayManifestV1 inputs{scope,24,1,35,3,16,12,0};
constexpr Order::State initial{{},0,10};
constexpr EventEnvelopeV1 fill{20,1,7,90,1,8,1,1};
constexpr std::array rows{
    Row{scope,{1,1,7,10,1},1,8,10,{Action::Open,10},{10,0,10}},
    Row{scope,fill,2,17,20,{Action::Fill,4},{20,4,6}},
    Row{scope,{1,1,7,30,1},3,19,20,{Action::Timer,0},{20,4,6,6}},
    Row{scope,fill,4,17,21,{Action::Fill,4},{21,4,6,6,true}},
    Row{scope,{21,1,7,90,2},5,21,22,{Action::Fill,2},{22,6,4,6}},
    Row{scope,{22,1,7,90,3},6,22,23,{Action::Cancelled,4},{23,6,0,6}}};
constexpr ReplayCutV1 cut{scope,rows.size(),0};

Session::Snapshot capture() {
  // Capture from a shorter verified run. The producer can subsequently
  // extend the log and the original session may already be gone.
  Session prefix(inputs,initial,{scope,2,0},std::span{rows}.first(2));
  assert(!prefix.snapshot());
  prefix.advance(10);
  assert(prefix.complete() && prefix.state()->deadline==20);
  const auto saved=prefix.snapshot();
  assert(saved && saved->ordinal()==2);
  return *saved;
}

void resume(const Session::Snapshot& saved) {
  Session uninterrupted(inputs,initial,cut,rows);
  uninterrupted.advance(13);
  assert(uninterrupted.complete() && uninterrupted.state()->view==rows.back().expected);
  Order::applied=Order::duplicates=0;
  Session continued(inputs,initial,cut,rows);
  assert(continued.resume_after(2,saved));
  assert(continued.clock().now_ns()==20 && continued.state()->view.working==6);
  continued.advance(100,0);
  assert(Order::applied==0 && Order::duplicates==0);
  // The next timer shares the snapshot timestamp. It must fire exactly once.
  continued.advance(5,2);
  assert(Order::applied==1 && continued.state()->view.cancel_requested==6);
  assert(continued.step() && continued.clock().now_ns()==21);
  assert(Order::duplicates==1 && continued.state()->view.position==4);
  auto second=continued.snapshot();
  assert(second && second->ordinal()==4);
  continued.advance(13);
  assert(continued.complete() && continued.state()==uninterrupted.state());
  assert(Order::applied==3 && Order::duplicates==1);
  Session from_duplicate(inputs,initial,cut,rows);
  assert(from_duplicate.resume_after(4,*second));
  assert(from_duplicate.clock().now_ns()==21 && from_duplicate.state()->view.repeated);
  from_duplicate.advance(13);
  assert(from_duplicate.complete() && from_duplicate.state()==uninterrupted.state());
  assert(Order::applied==5 && Order::duplicates==1);
}

void reject(const Session::Snapshot& saved) {
  Order::applied=Order::duplicates=0;
  const auto fails=[&](Session& session,std::string_view field,U ordinal=2) {
    assert(!session.resume_after(ordinal,saved) && !session.step());
    assert(!session.complete() && !session.snapshot() && !session.state());
    assert(session.difference().field==field);
    assert(!Order::applied && !Order::duplicates);
  };
  Session wrong_cut(inputs,initial,cut,rows);
  fails(wrong_cut,"snapshot_cut",3);
  Session wrong_initial(inputs,{{},0,11},cut,rows);
  fails(wrong_initial,"snapshot_inputs");
  for (auto member:{&ReplayManifestV1::domain,&ReplayManifestV1::schema,
                    &ReplayManifestV1::code,&ReplayManifestV1::configuration,
                    &ReplayManifestV1::initial,&ReplayManifestV1::references,
                    &ReplayManifestV1::seed}) {
    auto changed=inputs;
    ++(changed.*member);
    Session other(changed,initial,cut,rows);
    fails(other,"snapshot_inputs");
  }
  auto experiment=inputs;
  experiment.experiment=true;
  Session fault_run(experiment,initial,cut,rows);
  fails(fault_run,"inputs");
  auto foreign=inputs;
  ++foreign.scope.generation;
  auto changed=rows;
  for (auto& row:changed) row.scope=foreign.scope;
  Session other_owner(foreign,initial,{foreign.scope,rows.size(),0},changed);
  fails(other_owner,"snapshot_inputs");
  auto absent=inputs;
  absent.code=0;
  Session no_code(absent,initial,cut,rows);
  fails(no_code,"inputs");
  changed=rows;
  ++changed[0].event.correlation_id;
  Session wrong_cause(inputs,initial,cut,changed);
  fails(wrong_cause,"snapshot_prefix");
  assert(wrong_cause.difference().ordinal==1);
  changed=rows;
  ++changed[0].input.lots;
  Session wrong_input(inputs,initial,cut,changed);
  fails(wrong_input,"snapshot_prefix");
  changed=rows;
  ++changed[1].expected.working;
  Session wrong_output(inputs,initial,cut,changed);
  fails(wrong_output,"snapshot_prefix");
  changed=rows;
  --changed[1].owner_ns;
  Session wrong_time(inputs,initial,cut,changed);
  fails(wrong_time,"snapshot_prefix");
  changed=rows;
  ++changed[3].input.lots;
  Session conflict(inputs,initial,cut,changed);
  fails(conflict,"identity");
  Session missing(inputs,initial,cut,std::span{rows}.first(5));
  fails(missing,"coverage");
  Order::drop_timer=true;
  Session incomplete(inputs,initial,cut,rows);
  fails(incomplete,"snapshot_state");
  Order::drop_timer=false;

  Session advanced(inputs,initial,cut,rows);
  assert(advanced.step() && !advanced.resume_after(2,saved));
  assert(!advanced.step() && advanced.difference().field=="snapshot_cut");
}
} // namespace

int main() {
  const auto saved=capture();
  resume(saved);
  reject(saved);
}

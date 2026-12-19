#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/fenced_counter_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <array>
#include <barrier>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <iostream>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <type_traits>
#include <unistd.h>

namespace {
using namespace gtrader;
using namespace execution_projection;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using Result=CounterDispatchV1;
using End=FencedCounterV1;
using Word=std::uint64_t;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr ems::RoutePlanV1 first{86,100,1,10,902,1,802,7,99,4,1,contracts::Side::Buy,100,31};
constexpr ems::RoutePlanV1 second{87,101,1,10,903,1,803,7,99,4,2,contracts::Side::Buy,100,31};
constexpr Fact one{0,Kind::Submit,first,1,0,301,0,0,4};
constexpr Fact two{0,Kind::Submit,second,3,0,302,0,0,4};
constexpr Fact cancel{0,Kind::CancelRequest,first,1,0,91,0,91};
constexpr Fact fill{0,Kind::Fill,first,1,2,804,21553,0,1,99};

void stale_sender() {
  End target(scope,8,2,16);
  static_assert(!std::is_copy_constructible_v<End::Channel>);
  const auto initial=target.cut();
  assert(initial && !target.activate(*initial,0,0));
  const auto old=target.activate(*initial,42,0);
  assert(old && !target.cut() && !target.activate(*initial,43,0));
  assert(target.try_command(*old,42,scope,one)==Result::Applied);
  assert(target.try_command(*old,42,scope,one)==Result::Replay);
  assert(target.revoke(*old) && !target.revoke(*old));
  const auto retired=target.cut();
  assert(retired && retired->facts==1 && retired->reserved==4);
  assert(target.try_command(*old,42,scope,two)==Result::Fenced);
  assert(target.try_command(*old,43,scope,cancel)==Result::Fenced);
  assert(target.try_report(scope,fill)==Result::Applied);
  assert(!target.activate(*retired,43,2));
  const auto current=target.cut();
  assert(current && current->position==1 && current->reserved==3 && current->facts==2);
  assert(target.try_report(scope,fill)==Result::Replay && target.cut()==current);
  assert(!target.activate(*current,42,2) && !target.activate(*current,43,0));
  const auto next=target.activate(*current,43,2);
  assert(next && !target.revoke(*old));
  assert(target.try_command(*old,43,scope,one)==Result::Fenced);
  assert(target.try_command(*old,43,scope,two)==Result::Fenced);
  assert(target.try_command(*old,43,scope,cancel)==Result::Fenced);
  assert(target.try_command(*next,42,scope,two)==Result::Fenced);
  assert(target.try_command(*next,43,scope,two)==Result::Applied);
  assert(target.try_command(*next,43,scope,cancel)==Result::Applied);
  assert(target.try_command(*next,43,scope,cancel)==Result::Replay);
  assert(target.revoke(*next));
  const auto closed=target.cut();
  assert(closed && closed->orders==2 && closed->facts==4 && closed->reserved==7);
}

void revoke_and_activate_are_exclusive() {
  // The competing command either takes effect before revoke or does not
  // take effect. A Busy/failed control result is not proof of retirement.
  constexpr unsigned rounds=96;
  std::barrier sync(2);
  for (unsigned i=0;i<rounds;++i) {
    End end(scope,8,2,16);
    const auto old=end.activate(end.cut().value(),42,0);
    assert(old);
    // Only the start is shared. Join before inspecting the result or
    // ending the lifetime of this round's receiver and channel.
    Result result{};
    std::thread writer([&] {
      sync.arrive_and_wait();
      result=end.try_command(*old,42,scope,one);
    });
    sync.arrive_and_wait();
    const bool revoked=end.revoke(*old);
    writer.join();
    assert(revoked || end.revoke(*old));
    assert(result==Result::Applied || result==Result::Busy || result==Result::Fenced);
    const auto cut=end.cut();
    assert(cut && cut->facts==std::size_t(result==Result::Applied));
    assert(cut->reserved==4*cut->facts);
    assert(end.try_command(*old,42,scope,one)==Result::Fenced && end.cut()==cut);
  }

  End end(scope,8,2,16);
  const auto cut=end.cut().value();
  std::optional<End::Channel> other;
  std::thread candidate([&] {
    sync.arrive_and_wait();
    if (auto c=end.activate(cut,42,0)) other.emplace(std::move(*c));
  });
  sync.arrive_and_wait();
  const auto local=end.activate(cut,42,0);
  candidate.join();
  assert(bool(local)!=bool(other));
  assert(end.try_command(local?*local:*other,42,scope,one)==Result::Applied);
}

void no_reuse_or_relabel() {
  End invalid(scope,0,2,16);
  assert(!invalid.cut());
  std::optional<End> endpoint;
  endpoint.emplace(scope,8,2,16);
  const auto start=endpoint->cut().value();
  auto previous=endpoint->activate(start,42,0);
  assert(previous);
  endpoint.emplace(scope,8,2,16);
  assert(!endpoint->activate(start,42,0));
  const auto next=endpoint->cut().value();
  auto issued=endpoint->activate(next,42,0);
  assert(issued);
  auto channel=std::move(*issued);
  auto wrong=scope;
  ++wrong.book_id;
  assert(endpoint->try_command(*previous,42,scope,one)==Result::Fenced);
  assert(endpoint->try_command(*issued,42,scope,one)==Result::Fenced);
  assert(endpoint->try_command(channel,42,wrong,one)==Result::Fenced);
  assert(endpoint->try_report(wrong,fill)==Result::Fenced);
  assert(endpoint->try_report(scope,one)==Result::Rejected);
  assert(endpoint->try_command(channel,42,scope,fill)==Result::Rejected);
  {
    runtime::HotPathIoScopeV1 hot;
    assert(!endpoint->revoke(channel));
    assert(endpoint->try_command(channel,42,scope,one)==Result::Applied);
  }
  assert(endpoint->revoke(channel));
  const auto after=endpoint->cut().value();
  assert(after.orders==1 && after.facts==1 && !after.isolated);
  {
    runtime::HotPathIoScopeV1 hot;
    assert(!endpoint->cut() && !endpoint->activate(after,43,2));
  }
  const auto last=endpoint->activate(after,UINT64_MAX,2);
  assert(last);
  auto old_book=two;
  old_book.quote_sequence=2;
  assert(endpoint->try_command(*last,UINT64_MAX,scope,old_book)==Result::Rejected);
  assert(endpoint->try_command(*last,UINT64_MAX,scope,two)==Result::Isolated);
  assert(endpoint->try_command(*last,UINT64_MAX,scope,cancel)==Result::Applied);
  assert(endpoint->try_report(scope,fill)==Result::Applied);
  assert(endpoint->revoke(*last));
  const auto closed=endpoint->cut().value();
  assert(closed.isolated && closed.facts==3 && !endpoint->activate(closed,1,2));
}

void protect_in_flight_reports() {
  // Four single-lot fills, acceptance, cancel request and confirmation must
  // all fit, including when a second submit competes for the same space.
  for (const Word lots:{Word{4},UINT64_MAX}) {
    End small(scope,UINT64_MAX,2,7);
    const auto channel=small.activate(small.cut().value(),42,0);
    auto order=one;
    order.lots=order.plan.lots=lots;
    assert(channel && small.try_command(*channel,42,scope,order)==Result::Rejected);
    assert(small.revoke(*channel));
    const auto cut=small.cut().value();
    assert(!cut.facts && !cut.orders && !cut.last_quote && !cut.reserved && !cut.isolated);
  }
  End full(scope,8,2,15);
  const auto channel=full.activate(full.cut().value(),42,0);
  assert(channel && full.try_command(*channel,42,scope,one)==Result::Applied);
  assert(full.try_command(*channel,42,scope,two)==Result::Rejected);
  const Fact accepted{0,Kind::Accepted,first,1,2,801};
  const Fact cancelled{0,Kind::Cancelled,first,1,3,802,0,91,4};
  assert(full.try_report(scope,accepted)==Result::Applied);
  assert(full.try_command(*channel,42,scope,cancel)==Result::Applied);
  assert(full.try_command(*channel,42,scope,cancel)==Result::Replay);
  assert(full.try_report(scope,cancelled)==Result::Applied);
  assert(full.try_report(scope,cancelled)==Result::Replay);
  assert(full.try_command(*channel,42,scope,two)==Result::Rejected);
  for (Word i=0;i<4;++i) {
    const Fact late{0,Kind::Fill,first,1,4+i,810+i,900+i,0,1,99};
    assert(full.try_report(scope,late)==Result::Applied);
    assert(full.try_report(scope,late)==Result::Replay);
  }
  assert(full.try_command(*channel,42,scope,one)==Result::Replay && full.revoke(*channel));
  const auto cut=full.cut().value();
  assert(cut.orders==1 && cut.facts==8 && cut.position==4 && !cut.reserved && !cut.isolated);

  // A complete fill or rejection releases unused report space immediately.
  auto entire=fill;
  entire.lots=4;
  const Fact refusal{0,Kind::Rejected,first,1,2,801};
  for (const auto& terminal:{entire,refusal}) {
    End released(scope,8,2,10);
    const auto fresh=released.activate(released.cut().value(),42,0);
    assert(fresh && released.try_command(*fresh,42,scope,one)==Result::Applied);
    assert(released.try_command(*fresh,42,scope,two)==Result::Rejected);
    assert(released.try_report(scope,terminal)==Result::Applied);
    assert(released.try_command(*fresh,42,scope,two)==Result::Applied);
  }
}

void cancellation_finality_at_activation() {
  End end(scope,8,2,12);
  const auto old=end.activate(end.cut().value(),42,0);
  assert(old && end.try_command(*old,42,scope,one)==Result::Applied);
  assert(end.try_command(*old,42,scope,cancel)==Result::Applied);
  const Fact cancelled{0,Kind::Cancelled,first,1,2,802,0,91,4};
  assert(end.try_report(scope,cancelled)==Result::Applied);
  assert(end.try_command(*old,42,scope,two)==Result::Rejected && end.revoke(*old));
  const auto frozen=end.cut().value();
  const Fact late{0,Kind::Fill,first,1,3,803,21553,0,1,99};
  assert(end.try_report(scope,late)==Result::Applied && !end.activate(frozen,43,1));
  const auto next=end.activate(end.cut().value(),43,1);
  assert(next && end.try_report(scope,late)==Result::Replay);
  assert(end.try_report(scope,cancelled)==Result::Replay);
  assert(end.try_command(*next,43,scope,cancel)==Result::Replay);
  // Only successful activation releases the three remaining late-fill slots.
  assert(end.try_command(*next,43,scope,two)==Result::Applied);
  const Fact conflict{0,Kind::Fill,first,1,4,804,21554,0,1,99};
  assert(end.try_report(scope,conflict)==Result::Rejected);
  const Fact valid{0,Kind::Fill,second,3,4,805,21555,0,1,99};
  assert(end.try_report(scope,valid)==Result::Applied && end.revoke(*next));
  const auto cut=end.cut().value();
  assert(cut.isolated && cut.facts==6 && cut.position==2 && cut.reserved==3);
  assert(!end.activate(cut,44,3));

  // The cancel request crossed the cut, but its confirmation did not.
  // Keep the entire remaining budget, including four late single-lot fills.
  End pending(scope,8,2,8);
  const auto prior=pending.activate(pending.cut().value(),42,0);
  assert(prior && pending.try_command(*prior,42,scope,one)==Result::Applied);
  assert(pending.try_command(*prior,42,scope,cancel)==Result::Applied);
  assert(pending.revoke(*prior));
  const auto current=pending.activate(pending.cut().value(),43,1);
  assert(current && pending.try_command(*current,43,scope,cancel)==Result::Replay);
  const Fact accepted{0,Kind::Accepted,first,1,2,801};
  assert(pending.try_report(scope,accepted)==Result::Applied);
  auto confirmation=cancelled;
  confirmation.source_sequence=3;
  assert(pending.try_report(scope,confirmation)==Result::Applied);
  for (Word i=0;i<4;++i) {
    const Fact trade{0,Kind::Fill,first,1,4+i,810+i,900+i,0,1,99};
    assert(pending.try_report(scope,trade)==Result::Applied);
    assert(pending.try_report(scope,trade)==Result::Replay);
  }
  assert(pending.try_command(*current,43,scope,cancel)==Result::Replay);
  assert(pending.revoke(*current));
  const auto filled=pending.cut().value();
  assert(filled.facts==8 && filled.position==4 && !filled.reserved && !filled.isolated);
}

void reported_conflicts_do_not_release_risk() {
  protect_in_flight_reports();
  cancellation_finality_at_activation();
  End end(scope,8,2,16);
  const auto old=end.activate(end.cut().value(),42,0);
  assert(old && end.try_command(*old,42,scope,one)==Result::Applied);
  assert(end.try_report(scope,fill)==Result::Applied);
  auto mismatch=fill;
  ++mismatch.lots;
  assert(end.try_report(scope,mismatch)==Result::Rejected);
  assert(end.try_command(*old,42,scope,two)==Result::Isolated);
  assert(end.try_command(*old,42,scope,cancel)==Result::Applied);
  auto late=fill;
  ++late.source_sequence;
  ++late.event_id;
  ++late.execution_id;
  assert(end.try_report(scope,late)==Result::Applied);
  assert(end.revoke(*old));
  const auto closed=end.cut();
  assert(closed && closed->orders==1 && closed->position==2 && closed->reserved==2);
  assert(closed->isolated && !end.activate(*closed,43,2));
}

// Test-only transport. One file descriptor per sender. Neither the command
// payload nor the sender chooses which channel is passed to the counter.
struct Input {
  std::FILE* stream;
  explicit Input(const char* fd) :stream(::fdopen(std::atoi(fd),"r")) { assert(stream); }
  ~Input() { std::fclose(stream); }
  Fact read() const {
    std::array<char,512> line{};
    assert(std::fgets(line.data(),line.size(),stream));
    std::istringstream input(line.data());
    Fact item{};
    auto& p=item.plan;
    unsigned kind{},side{};
    std::string tag;
    assert(input>>tag>>kind>>item.quote_sequence>>item.event_id>>item.cancel_request_id
                >>p.plan_id>>p.intent_id>>p.tenant_id>>p.account_id>>p.order_id>>p.order_revision
                >>p.reservation_id>>p.venue_id>>p.instrument_id>>p.lots>>p.risk_token>>side
                >>p.limit_price_ticks>>p.expected_venue_session_id);
    assert(tag=="ORDER" && !(input>>tag) && (kind==1 || kind==4) && side==1);
    item.kind=static_cast<Kind>(kind);
    p.side=contracts::Side::Buy;
    if (item.kind==Kind::Submit) item.lots=p.lots;
    return item;
  }
};

void expect(std::string_view command) {
  std::string line;
  assert(std::getline(std::cin,line) && line==command);
}

void receive(std::string_view mode,const Input& original,const Input& replacement) {
  const bool late=mode=="late",denied=mode=="missing" || mode=="cash";
  const bool changed=mode=="changed",lost=mode=="lost_grant";
  assert(changed || lost || late || denied || mode=="before" || mode=="queued" || mode=="after");
  End end(scope,8,64,512);
  const auto old=end.activate(end.cut().value(),42,0);
  assert(old);
  const auto a=original.read(),b=original.read();
  assert(a==one && b.kind==Kind::Submit && b.quote_sequence==3 && b.plan.order_id==903);
  assert(end.try_command(*old,42,scope,a)==Result::Applied);
  assert(end.try_command(*old,42,scope,b)==Result::Applied);
  const Fact initial{0,Kind::Fill,a.plan,1,2,1001,21553,0,4,99};
  const Fact working{0,Kind::Accepted,b.plan,3,3,1002};
  assert(end.try_report(scope,initial)==Result::Applied);
  assert(end.try_report(scope,working)==Result::Applied);
  std::cout<<"LIVE 4 4"<<std::endl;
  expect("REVOKE");
  assert(end.revoke(*old));
  const auto frozen=end.cut().value();
  assert(frozen.term==42 && frozen.facts==4 && frozen.orders==2 && frozen.last_quote==3);
  assert(frozen.position==4 && frozen.reserved==4 && !frozen.isolated);
  const Fact additional{0,Kind::Fill,b.plan,3,4,1003,21554,0,1,98};
  if (late) {
    assert(end.try_report(scope,additional)==Result::Applied);
    assert(!end.activate(frozen,43,5));
    assert(end.try_report(scope,additional)==Result::Replay);
  }
  const auto cut=end.cut().value();
  if (late) assert(cut.position==5 && cut.reserved==3 && cut.facts==5);
  std::cout<<"FROZEN "<<cut.position<<' '<<cut.reserved<<std::endl;
  const auto refuse_old=[&] {
    const auto stale=original.read(),withdraw=original.read();
    assert(stale.kind==Kind::Submit && stale.quote_sequence==5 && stale.plan.order_id==904);
    assert(withdraw.kind==Kind::CancelRequest && withdraw.plan==b.plan);
    const Word claim=mode=="before"?42:43;
    assert(end.try_command(*old,claim,scope,stale)==Result::Fenced);
    assert(end.try_command(*old,claim,scope,withdraw)==Result::Fenced);
    std::cout<<"FENCED 2"<<std::endl;
  };
  if (mode=="before" || denied) refuse_old();
  if (denied) {
    expect("SKIP");
    assert(end.cut()==cut);
  } else if (lost) {
    expect("ACTIVATE");
    const auto unconfirmed=end.activate(cut,43,5);
    assert(unconfirmed && !end.cut() && !end.activate(cut,43,5));
    std::cout<<"UNCONFIRMED"<<std::endl;
    refuse_old();
    // Only the trusted receiver can retire the unused channel. A lost
    // acknowledgement is never a reason to reissue the same grant.
    assert(end.revoke(*unconfirmed));
    const auto retired=end.cut().value();
    assert(retired.term==43 && retired.facts==4 && retired.orders==2);
    assert(!end.activate(retired,43,5) && !end.activate(cut,44,5));
  } else if (changed) {
    // The target has completed its queries but the next quote stream is
    // still stopped. A new execution makes that exact handoff obsolete.
    expect("ACTIVATE");
    assert(end.try_report(scope,additional)==Result::Applied);
    assert(!end.activate(cut,43,5));
    std::cout<<"REQUERY"<<std::endl;
    refuse_old();
  } else {
    expect("ACTIVATE");
    const auto channel=end.activate(cut,43,5);
    assert(channel && !end.activate(cut,43,5));
    std::cout<<"ACTIVE 43"<<std::endl;
    if (mode=="queued" || late) refuse_old();
    const auto current=replacement.read();
    assert(current.kind==Kind::Submit && current.quote_sequence==6 && current.plan.order_id==907);
    assert(end.try_command(*channel,43,scope,current)==Result::Applied);
    assert(end.try_command(*channel,43,scope,current)==Result::Replay);
    std::cout<<"ACCEPTED "<<current.plan.order_id<<std::endl;
    if (mode=="after") refuse_old();
    std::string tag,id;
    assert(std::cin>>tag>>id && tag=="TRADE" && id==(late?"T3":"T2"));
    const Word execution=(Word(id[0])<<8)|Word(id[1]);
    const Fact trade{0,Kind::Fill,current.plan,current.quote_sequence,late?5U:4U,
                     1004,execution,0,4,99};
    assert(end.try_report(scope,trade)==Result::Applied);
    assert(end.try_report(scope,trade)==Result::Replay);
    std::cout<<"TRADED "<<trade.execution_id<<std::endl;
    assert(end.revoke(*channel));
  }
  const auto closed=end.cut().value();
  if (changed)
    assert(closed.term==42 && closed.orders==2 && closed.facts==5 && closed.position==5);
  if (!denied && !changed && !lost)
    assert(closed.term==43 && closed.orders==3 && closed.last_quote==6 && !closed.isolated);
  std::cout<<"CLOSED "<<closed.position<<' '<<closed.reserved<<' '<<closed.facts<<std::endl;
}
} // namespace

int main(int argc,char** argv) {
  ::alarm(30);
  if (argc==4) receive(argv[1],Input(argv[2]),Input(argv[3]));
  else {
    assert(argc==1);
    stale_sender();
    revoke_and_activate_are_exclusive();
    no_reuse_or_relabel();
    reported_conflicts_do_not_release_risk();
  }
}

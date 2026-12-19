#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/fenced_counter_v1.hpp>
#include "counter_live_query_v1.hpp"
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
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

void retired_history_keeps_its_prefix() {
  std::optional<End> endpoint;
  auto& end=endpoint.emplace(scope,8,2,16);
  assert(!end.history());
  const auto old=end.activate(end.cut().value(),42,0);
  assert(old && end.try_command(*old,42,scope,one)==Result::Applied);
  assert(!end.history() && end.revoke(*old));
  {
    runtime::HotPathIoScopeV1 hot;
    assert(!end.history());
  }
  const auto before=end.history().value();
  static_assert(std::is_same_v<decltype(before.facts()),std::span<const Fact>>);
  assert(before.cut==end.cut() && before.facts().size()==1 && before.facts()[0]==one);

  // Either the report or the reader may get the turn first. The reader
  // must never see the new position without the corresponding execution.
  std::barrier start(2);
  Result result{};
  std::thread writer([&] {
    start.arrive_and_wait();
    result=end.try_report(scope,fill);
  });
  start.arrive_and_wait();
  const auto racing=end.history();
  writer.join();
  if (result==Result::Busy) result=end.try_report(scope,fill);
  assert(result==Result::Applied);
  assert(!end.activate(before.cut,43,2));
  const auto after=end.history().value();
  assert(after.cut==end.cut() && after.cut.facts==2 && after.cut.position==1);
  assert(before.facts().data()==after.facts().data());
  if (racing) {
    assert(racing->cut==before.cut || racing->cut==after.cut);
    assert(racing->facts().data()==before.facts().data() && racing->facts().size()==racing->cut.facts);
  }
  const auto next=end.activate(after.cut,43,2);
  assert(next && !end.history() && end.try_command(*next,43,scope,two)==Result::Applied);
  endpoint.reset();
  assert(before.facts().size()==1 && before.facts()[0]==one);
  assert(after.facts().size()==2 && after.facts()[0]==one && after.facts()[1]==fill);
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
  assert(closed->isolated && !end.history() && !end.activate(*closed,43,2));
}

constexpr CounterReferenceRangeV1 numbers{scope,5,100000000000ULL,64,65,301,902,1,802,86};

// Test-only transport. One file descriptor per sender. Neither the command
// payload nor the sender chooses which channel is passed to the counter.
struct Input {
  std::FILE* stream;
  explicit Input(const char* fd) :stream(::fdopen(std::atoi(fd),"r")) { assert(stream); }
  ~Input() { std::fclose(stream); }
  Fact read(const Fact* cancelled=nullptr) const {
    std::array<char,512> line{};
    assert(std::fgets(line.data(),line.size(),stream));
    return live_test::parse_command(line.data(),numbers,cancelled);
  }
};

std::string trade_id(Word execution) {
  assert(execution>>8=='T' && (execution&255)>='1' && (execution&255)<='9');
  return {'T',static_cast<char>(execution&255)};
}

// The single offline broker assigns EX numbers in acceptance order. Read
// only the revoked prefix, never a relay's copy of attempted commands.
std::string query(const End::History& history,Word version) {
  CounterSnapshotV1 q;
  for (auto& end:q.ends) end.cut=version;
  const auto& cut=history.cut;
  assert(cut.scope==scope && !cut.isolated && cut.position>=0);
  for (const auto& f:history.facts()) {
    if (f.kind==Kind::Submit) {
      auto& row=q.orders.emplace_back();
      row.client={3,7,std::to_string(numbers.reference(f).value())};
      row.order_sys_id="EX"+std::to_string(q.orders.size());
      row.lots=row.working=f.plan.lots;
      row.limit_ticks=f.plan.limit_price_ticks;
      row.status=CounterOrderStatusV1::Working;
      continue;
    }
    // Fixed three-order fixture. The real recovery adapter independently
    // validates every reference, price, status and account component.
    auto& row=q.orders.at(f.plan.risk_token-1);
    if (f.kind==Kind::Accepted || f.kind==Kind::CancelRequest) continue;
    if (f.kind==Kind::Cancelled) {
      assert(row.working==f.lots && f.cancel_request_id==92);
      row.working=0;
      row.status=CounterOrderStatusV1::Cancelled;
      continue;
    }
    assert(f.kind==Kind::Fill);
    assert(row.working>=f.lots);
    row.working-=f.lots;
    row.filled+=f.lots;
    if (!row.working) row.status=CounterOrderStatusV1::Filled;
    q.trades.push_back({row.order_sys_id,row.client.order_ref,trade_id(f.execution_id),
                        f.plan.side,f.lots,f.price_ticks,true});
  }
  assert(q.orders.size()==cut.orders);
  std::ranges::reverse(q.orders);
  std::ranges::reverse(q.trades);
  auto& p=q.position.emplace();
  p.long_today=static_cast<Word>(cut.position);
  p.used_margin=10*p.long_today;
  p.frozen_margin=10*cut.reserved;
  auto& f=q.funds.emplace();
  f.balance=132-p.long_today;
  f.current_margin=p.used_margin;
  f.frozen_margin=p.frozen_margin;
  f.frozen_commission=cut.reserved;
  f.commission=p.long_today;
  assert(f.balance>=f.current_margin+f.frozen_margin+f.frozen_commission);
  f.available=f.balance-f.current_margin-f.frozen_margin-f.frozen_commission;
  return live_test::response(q);
}

void receive(std::string_view mode,const Input& original,const Input& replacement) {
  const bool late=mode=="late";
  const bool denied=mode=="missing" || mode=="partial" || mode=="unsealed" || mode=="cash";
  const bool changed=mode=="changed",lost=mode=="lost_grant";
  const bool altered=mode=="trade_id" || mode=="exchange" || mode=="price" || mode=="reference";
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
  std::cout<<"LIVE 4 4 "<<trade_id(initial.execution_id)<<std::endl;
  std::string tag,receipt;
  Word last{},barrier{};
  assert(std::cin>>tag>>last>>barrier && tag=="REVOKE" && last==5 && barrier==105);
  if (mode=="no_proof") {
    End foreign(scope,8,64,512);
    auto wrong=foreign.activate(foreign.cut().value(),42,0);
    assert(wrong && !end.revoke(*wrong) && !end.history() && !end.cut());
    std::cout<<"NO_PROOF"<<std::endl;
    return;
  }
  assert(end.revoke(*old));
  const auto frozen=end.cut().value();
  assert(frozen.term==42 && frozen.facts==4 && frozen.orders==2 && frozen.last_quote==3);
  assert(frozen.position==4 && frozen.reserved==4 && !frozen.isolated);
  const Fact additional{0,Kind::Fill,b.plan,3,4,1003,21554,0,1,98};
  if (late) {
    assert(end.try_report(scope,additional)==Result::Applied);
    assert(!end.activate(frozen,43,last));
    assert(end.try_report(scope,additional)==Result::Replay);
  }
  const auto history=end.history().value();
  const auto& cut=history.cut;
  const auto response=query(history,204);
  const auto next=cut.term+1;
  std::ostringstream proof;
  proof<<cut.term<<' '<<next<<' '<<last<<' '<<barrier;
  // This simulator owns all submissions and executions. Both old
  // requests have a final disposition, including the working order.
  const auto coverage=[](const End::History& view,Word version) {
    const auto trades=std::ranges::count(view.facts(),Kind::Fill,&Fact::kind);
    const auto cancels=std::ranges::count(view.facts(),Kind::CancelRequest,&Fact::kind);
    assert(cancels==std::ranges::count(view.facts(),Kind::Cancelled,&Fact::kind));
    assert(view.cut.facts==view.cut.orders+trades+1+2*cancels);
    std::ostringstream out;
    out<<version<<' '<<view.cut.orders<<' '<<trades<<" 1 1 1";
    return out.str();
  };
  std::cout<<"FROZEN "<<proof.str()<<' '<<coverage(history,204)<<'\n'
           <<"QUERY "<<cut.position<<' '<<cut.reserved<<' '<<cut.facts<<' '<<response<<std::endl;
  const auto refuse_old=[&] {
    const auto stale=original.read(),withdraw=original.read(&b);
    assert(stale.kind==Kind::Submit && stale.quote_sequence==5 && stale.plan.order_id==904);
    assert(withdraw.kind==Kind::CancelRequest && withdraw.plan==b.plan);
    const Word claim=mode=="before"?42:43;
    assert(end.try_command(*old,claim,scope,stale)==Result::Fenced);
    assert(end.try_command(*old,claim,scope,withdraw)==Result::Fenced);
    std::cout<<"FENCED 2"<<std::endl;
  };
  if (mode=="before" || denied) refuse_old();
  assert(std::getline(std::cin>>std::ws,receipt));
  std::ostringstream expected;
  expected<<"READY "<<cut.position<<' '<<cut.reserved<<' '<<proof.str()<<' '<<response;
  const bool matched=receipt==expected.str();
  if (changed) assert(end.try_report(scope,additional)==Result::Applied);
  // The case selects the fault, never the permission. Only exact evidence
  // and the same still-current local cut can release a channel.
  const auto channel=matched ? end.activate(cut,next,last) : std::nullopt;
  if (denied || mode=="host_prefix") {
    assert(receipt=="SKIP" && !channel && end.cut()==cut);
  } else if (changed || altered) {
    assert(matched==changed && !channel);
    std::cout<<"REQUERY"<<std::endl;
    refuse_old();
  } else if (lost) {
    assert(channel && !end.cut() && !end.activate(cut,next,last));
    std::cout<<"UNCONFIRMED"<<std::endl;
    refuse_old();
    assert(end.revoke(*channel));
    const auto retired=end.cut().value();
    assert(retired.term==next && retired.facts==4 && retired.orders==2);
    assert(!end.activate(retired,next,last) && !end.activate(cut,next+1,last));
  } else {
    assert(channel && !end.activate(cut,next,last));
    std::cout<<"ACTIVE "<<next<<std::endl;
    if (mode=="queued" || late) refuse_old();
    const auto current=replacement.read();
    assert(current.kind==Kind::Submit && current.quote_sequence==6 && current.plan.order_id==907);
    assert(end.try_command(*channel,next,scope,current)==Result::Applied);
    assert(end.try_command(*channel,next,scope,current)==Result::Replay);
    const auto ref=numbers.reference(current).value();
    std::cout<<"ACCEPTED "<<current.plan.order_id<<' '<<ref<<std::endl;
    if (mode=="after" || mode=="reopen_exchange") refuse_old();
    const Fact trade{0,Kind::Fill,current.plan,current.quote_sequence,late?5U:4U,
                     1004,late?21555U:21554U,0,4,99};
    assert(end.try_report(scope,trade)==Result::Applied);
    assert(end.try_report(scope,trade)==Result::Replay);
    std::cout<<"FILL "<<ref<<' '<<trade.lots<<' '<<trade.price_ticks<<' '
             <<trade_id(trade.execution_id)<<std::endl;
    if (mode=="host_loss" || mode=="host_partition") {
      // Keep the connection live through durable confirmation. Probe the
      // exact accepted command and execution again after any stale traffic.
      std::ostringstream confirmed;
      confirmed<<next<<' '<<current.plan.order_id<<' '<<trade_id(trade.execution_id)
               <<' '<<cut.facts+2;
      assert(std::getline(std::cin,receipt) && receipt=="DURABLE "+confirmed.str());
      if (mode=="host_partition") refuse_old();
      assert(end.try_command(*channel,next,scope,current)==Result::Replay);
      assert(end.try_report(scope,trade)==Result::Replay);
      std::cout<<"UNIQUE "<<confirmed.str()<<std::endl;
      // A new request on the same live connection must still be able to
      // protect a working order from the retired generation.
      const auto protect=replacement.read(&b);
      assert(protect.plan==b.plan && protect.cancel_request_id==92);
      assert(end.try_command(*channel,next,scope,protect)==Result::Applied);
      assert(end.try_command(*channel,next,scope,protect)==Result::Replay);
      const Fact cancelled{0,Kind::Cancelled,b.plan,3,5,1005,0,92,4};
      assert(end.try_report(scope,cancelled)==Result::Applied);
      assert(end.try_report(scope,cancelled)==Result::Replay);
      std::cout<<"CANCELLED "<<cancelled.cancel_request_id<<' '<<cancelled.lots<<std::endl;
      assert(std::getline(std::cin,receipt) && receipt=="RETIRE");
    }
    assert(end.revoke(*channel));
  }
  const auto final=end.history().value();
  const auto& closed=final.cut;
  if (changed)
    assert(closed.term==42 && closed.orders==2 && closed.facts==5 && closed.position==5);
  if (!channel && !changed) assert(closed==cut);
  std::cout<<"CLOSED "<<closed.position<<' '<<closed.reserved<<' '<<closed.facts;
  if (channel && !lost) {
    assert(closed.term==43 && closed.orders==3 && closed.last_quote==6 && !closed.isolated);
    const auto last_response=query(final,205);
    std::cout<<" SEALED "<<closed.term<<' '<<coverage(final,205)<<' '<<last_response<<std::endl;
    assert(std::getline(std::cin,receipt));
    std::cout<<(receipt=="READBACK "+last_response ? "MATCH" : "DIFFERENT");
  }
  std::cout<<std::endl;
}
} // namespace

int main(int argc,char** argv) {
  ::alarm(30);
  if (argc==4) receive(argv[1],Input(argv[2]),Input(argv[3]));
  else {
    assert(argc==1);
    stale_sender();
    retired_history_keeps_its_prefix();
    revoke_and_activate_are_exclusive();
    no_reuse_or_relabel();
    reported_conflicts_do_not_release_risk();
  }
}

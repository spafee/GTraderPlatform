#ifdef NDEBUG
#undef NDEBUG
#endif
#include <gtrader/execution_projection/counter_replay_v1.hpp>
#include <gtrader/execution_projection/counter_checkpoint_v1.hpp>
#include <gtrader/execution_projection/counter_snapshot_v1.hpp>
#include <gtrader/execution_projection/counter_resources_v1.hpp>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <fstream>
#include <semaphore>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <type_traits>

namespace {
using namespace gtrader::execution_projection::counter;
namespace rt=gtrader::runtime;
using Action=CounterActionV1;
using Origin=CounterOriginV1;
using Risk=CounterPositionRiskV1;
using Event=CounterEventV1;
using View=CounterViewV1;
using Row=CounterRecordV1;
using Session=CounterReplaySessionV1;
using Rows=std::vector<Row>;
constexpr rt::ReplayScopeV1 group{1,99,7,11};
constexpr rt::ReplayManifestV1 inputs{group,486,1,35,3,16,12,0};
static_assert(!std::is_default_constructible_v<Session::Snapshot>);

Event bind(U segment=7,U route=0) {
  Event e{};
  e.action=Action::Bind;
  e.vendor=Vendor::Ctp;
  e.segment=segment;
  e.route=route;
  e.day=segment==7 ? 20241128 : 20241129;
  e.scope={1,10,7,99,31+segment,90,7+route,42+segment,e.day,300,20,3,7+segment};
  e.initial={2,1,3,2,Risk::CloseRule::YesterdayFirst};
  e.producer=91;
  e.epoch=51+segment;
  e.opening=5000;
  e.margin=100;
  e.fee=2;
  return e;
}
Event order(Event b,Action action,U id,Side side,Offset offset) {
  b.action=action;
  b.connection=b.segment+10;
  b.order=id;
  b.side=side;
  b.offset=offset;
  b.producer=b.epoch=b.opening=b.margin=b.fee=0;
  b.initial={};
  return b;
}
Event report(Event submitted,Action action,U sequence,U first,U lots=0) {
  auto e=submitted;
  e.action=action;
  e.origin=Origin::Push;
  e.system=Id("00001");
  e.server='X';
  e.event=first+sequence-2;
  e.sequence=sequence;
  e.lots=lots;
  e.ticks=0;
  return e;
}
Event correction(const Event& fill,U revision,U quantity,Amount price) {
  auto e=fill;
  e.action=Action::Correct;
  e.target=fill.event;
  e.sequence=e.revision=revision;
  e.predecessor=revision-1;
  e.correction=800+revision;
  e.producer=91;
  e.epoch=51+e.segment;
  e.event=900+revision;
  e.lots=quantity;
  e.ticks=price;
  e.reference=e.system={};
  return e;
}

void record(Rows& rows,const Event& e,const View& v,U now) {
  const U n=rows.size()+1;
  rows.push_back({group,{100+n,1,99,81,n},n,now,now,e,v});
}
View expect(U admitted,U filled,Amount net,Risk::Buckets longs,Risk::Buckets shorts) {
  const auto held=admitted-filled;
  return {held,filled,2*filled,100*filled,100*held,2*held,5000-admitted*102,net,longs,shorts};
}

Rows lifecycle(bool cancel_first) {
  Rows r;
  auto grant=bind();
  record(r,grant,expect(0,0,0,{2,1},{3,2}),10);
  auto a=order(grant,Action::Reserve,120,Side::Buy,Offset::Close);
  a.lots=4;
  auto locked=expect(4,0,0,{2,1},{3,2,2,2});
  record(r,a,locked,11);
  a.action=Action::Submit;
  a.reference=Id("001");
  a.event=602;
  a.ticks=100;
  record(r,a,locked,12);
  const auto ack=report(a,Action::Accepted,2,700);
  auto raw=ack;
  raw.action=Action::OrderNotice;
  record(r,raw,locked,13);
  record(r,ack,locked,13);
  auto cancel=order(grant,Action::Cancel,120,Side::Buy,Offset::Close);
  cancel.event=cancel.cancel=310;
  record(r,cancel,locked,14);
  auto fill=report(a,Action::Fill,cancel_first ? 4 : 3,700,1);
  fill.execution=Id("E1");
  fill.ticks=99;
  auto rest=report(a,Action::Cancelled,cancel_first ? 3 : 4,700,cancel_first ? 4 : 3);
  rest.cancel=310;
  const auto partial=expect(4,1,1,{2,1},{3,1,2,1});
  if (cancel_first) record(r,rest,locked,20);
  raw=fill;
  raw.action=Action::TradeNotice;
  record(r,raw,locked,20);
  record(r,fill,partial,20);
  const auto duplicate=r.back();
  if (!cancel_first) record(r,rest,partial,20);
  // The first two close lots belong to yesterday. A larger replacement
  // consumes one today lot without releasing the last frozen lot.
  record(r,correction(fill,1,3,98),expect(4,3,3,{2,1},{2,0,1,0}),21);
  auto next=bind(8);
  record(r,next,expect(4,3,3,{0,3},{0,2,0,1}),30);
  // Same external reference, system and execution id in a fresh venue session.
  auto b=order(next,Action::Reserve,121,Side::Sell,Offset::Open);
  b.lots=3;
  const auto pending=expect(7,3,3,{0,3},{0,2,0,1,3});
  record(r,b,pending,31);
  b.action=Action::Submit;
  b.reference=a.reference;
  b.event=603;
  b.ticks=100;
  record(r,b,pending,32);
  record(r,report(b,Action::Accepted,2,710),pending,33);
  auto sale=report(b,Action::Fill,3,710,2);
  sale.execution=fill.execution;
  sale.ticks=101;
  record(r,sale,expect(7,5,1,{0,3},{2,2,0,1,1}),34);
  auto late=report(a,Action::Fill,5,700,1);
  late.execution=Id("E2");
  late.ticks=99;
  late.day=next.day;
  record(r,late,expect(7,6,2,{0,3},{2,1,0,0,1}),35);
  // Reverse and then replace the prior segment's original execution.
  fill.day=next.day;
  record(r,correction(fill,2,0,0),expect(7,3,-1,{0,3},{2,4,0,3,1}),36);
  record(r,correction(fill,3,2,97),expect(7,5,1,{0,3},{2,2,0,1,1}),37);
  auto proof=order(grant,Action::Final,120,Side::Buy,Offset::Close);
  proof.day=next.day;
  proof.finality={903,3,5,true,true};
  const auto cleared=expect(7,5,1,{0,3},{2,2,0,0,1});
  record(r,proof,cleared,38);
  record(r,proof,cleared,38);
  // A native query, repeated archive delivery and lost connection have
  // no financial authority. Redelivery observes the latest economics.
  raw.action=Action::QueryEvidence;
  raw.origin=Origin::Query;
  raw.day=next.day;
  raw.lots=31;
  record(r,raw,cleared,39);
  auto repeat=duplicate;
  repeat.owner_ns=40;
  repeat.ordinal=r.size()+1;
  repeat.expected=cleared;
  r.push_back(repeat);
  auto revised=expect(7,4,2,{0,3},{1,2,0,0,2});
  record(r,correction(sale,1,1,103),revised,41);
  raw.action=Action::Failure;
  raw.origin=Origin::Push;
  record(r,raw,revised,42);
  raw.action=Action::Disconnected;
  raw.origin=Origin::Owner;
  record(r,raw,revised,43);
  return r;
}

rt::ReplayCutV1 cut(const Rows& rows) { return {group,rows.size(),0}; }
Session::Snapshot prefix(const Rows& rows,U n) {
  Session s(inputs,{},{group,n,0},std::span{rows}.first(n));
  assert(!s.snapshot());
  s.advance(UINT64_MAX);
  assert(s.complete() && s.snapshot()->ordinal()==n);
  return *s.snapshot();
}
void paced(const Rows& rows) {
  Session full(inputs,{},cut(rows),rows);
  full.advance(33);
  assert(full.complete() && full.state()->view==rows.back().expected);
  const auto state=full.state().value();
  assert(state.orders.at({7,120}).notional_ticks==293 && state.orders.at({8,121}).notional_ticks==103);
  assert(state.fills.size()==3 && state.accounts.size()==1 && state.contracts.size()==1);
  const auto& original=state.fills.at({7,0,rows[7].input.event});
  assert(original.price==99 && original.original==1 && original.effective_price==97 &&
         original.effective==2 && original.revision==3);
  Session one(inputs,{},cut(rows),rows);
  for (const auto& r:rows)
    assert(one.step() && one.clock().now_ns()==r.owner_ns && one.state()->view==r.expected);
  assert(one.complete() && !one.step() && one.state()==full.state());
  // Stop inside the equal-time group, restart, stop again after the
  // reversal, then resume only the suffix into another isolated session.
  const auto saved=prefix(rows,7);
  auto second=[&]{
    Session restarted(inputs,{},cut(rows),rows);
    assert(restarted.resume_after(7,saved) && restarted.clock().now_ns()==20);
    restarted.advance(UINT64_MAX,0);
    assert(restarted.snapshot()->ordinal()==7);
    restarted.advance(5,2);
    assert(restarted.snapshot()->ordinal()==9 && restarted.clock().now_ns()==20);
    restarted.advance(13,2);
    assert(restarted.snapshot()->ordinal()==17 && restarted.clock().now_ns()==36);
    return *restarted.snapshot();
  }();
  Session resumed(inputs,{},cut(rows),rows);
  assert(resumed.resume_after(17,second) && resumed.step());
  resumed.advance(11,3);
  assert(resumed.complete() && resumed.state()==full.state());
  Session fast(inputs,{},cut(rows),rows);
  fast.advance(9,4);
  assert(fast.complete() && fast.state()==full.state());
}

void rejected(const Rows& rows,U ordinal,Text field="transition") {
  Session s(inputs,{},cut(rows),rows);
  s.advance(UINT64_MAX);
  assert(s.difference().ordinal==ordinal && s.difference().field==field &&
         !s.snapshot() && !s.state() && !s.complete() && !s.step());
}
void differences(const Rows& original,const Rows& other) {
  const auto saved=prefix(original,8);
  Session changed(inputs,{},cut(other),other);
  assert(!changed.resume_after(8,saved) && changed.difference().field=="snapshot_prefix" &&
         changed.difference().ordinal==7);
  auto newer=inputs;
  ++newer.configuration;
  Session old(newer,{},cut(original),original);
  assert(!old.resume_after(8,saved) && old.difference().field=="snapshot_inputs");
  Session short_tail(inputs,{},cut(original),std::span{original}.first(original.size()-1));
  assert(short_tail.difference().field=="coverage" && !short_tail.resume_after(8,saved));
  Session lost(inputs,{},{group,original.size(),5},original);
  assert(lost.difference().field=="loss" && lost.difference().ordinal==5 && !lost.step());
  auto changed_at=[&](U ordinal,auto alter,Text field="transition"){
    auto rows=original;
    alter(rows[ordinal-1]);
    rejected(rows,ordinal,field);
  };
  changed_at(2,[](Row& r){++r.expected.shorts.frozen_yesterday;},"shorts.frozen_yesterday");
  changed_at(8,[](Row& r){++r.expected.commission;},"commission");
  changed_at(10,[](Row& r){++r.expected.available;},"available");
  changed_at(11,[](Row& r){++r.expected.longs.yesterday;},"longs.yesterday");
  changed_at(15,[](Row& r){++r.expected.shorts.pending_open;},"shorts.pending_open");
  changed_at(17,[](Row& r){++r.expected.position;},"position");
  changed_at(2,[](Row& r){r.input.lots=6;});
  changed_at(2,[](Row& r){r.input.origin=Origin::Query;});
  changed_at(5,[](Row& r){r.input.reference=Id("other");});
  changed_at(15,[](Row& r){++r.input.server;});
  changed_at(15,[](Row& r){++r.input.connection;});
  changed_at(10,[](Row& r){r.input.ticks=101;});
  changed_at(10,[](Row& r){++r.input.producer;});
  changed_at(10,[](Row& r){++r.input.epoch;});
  changed_at(11,[](Row& r){++r.input.opening;});
  changed_at(16,[](Row& r){--r.input.day;});
  changed_at(17,[](Row& r){r.input.predecessor=0;});
  changed_at(18,[](Row& r){r.input.execution=Id("E2");});
  changed_at(19,[](Row& r){r.input.finality.late_window_closed=false;});
  changed_at(20,[](Row& r){--r.input.finality.cut;});
  changed_at(22,[](Row& r){++r.input.lots;},"identity");
  changed_at(23,[](Row& r){r.input.target=701;});
  changed_at(24,[](Row& r){--r.ordinal;},"ordinal");
  auto reconnected=original;
  auto query=original[20].input;
  ++query.connection;
  record(reconnected,query,original.back().expected,44);
  Session lookup(inputs,{},cut(reconnected),reconnected);
  lookup.advance(UINT64_MAX);
  assert(lookup.complete() && lookup.state()->view==original.back().expected);
  record(reconnected,original[19].input,original.back().expected,45);
  rejected(reconnected,reconnected.size());
  auto rows=original;
  rows[14].expected.held++;
  rows[15].expected.position++;
  rejected(rows,15,"held");
}

bool matched(const Rows& rows) {
  Session session(inputs,{},cut(rows),rows);
  session.advance(UINT64_MAX);
  assert(session.complete());
  return session.state()->notices_matched();
}

// Revalue an older fill across two successive receipts. The second
// segment retains an untransmitted order at the first switch and withdraws
// it after a barrier. Neither posting may lose or duplicate a reservation.
void handoff() {
  Rows r;
  const auto initial=bind();
  const auto locked=expect(4,0,0,{2,1,0,0,4},{3,2});
  record(r,initial,expect(0,0,0,{2,1},{3,2}),10);
  auto a=order(initial,Action::Reserve,120,Side::Buy,Offset::Open);
  a.lots=4;
  record(r,a,locked,11);
  a.action=Action::Submit;
  a.reference=Id("001"); a.event=602; a.ticks=100;
  record(r,a,locked,12);
  const auto accepted=report(a,Action::Accepted,2,700);
  auto ack=accepted;
  ack.action=Action::OrderNotice;
  ack.order=0; ack.state=U(State::Working); ack.lots=4; ack.ticks=100;
  record(r,ack,locked,13);
  record(r,accepted,locked,13);
  auto trade=report(a,Action::Fill,3,700,4);
  trade.execution=Id("E1"); trade.ticks=99;
  auto raw=trade;
  raw.action=Action::TradeNotice;
  raw.order=0;
  record(r,raw,locked,14);
  record(r,trade,expect(4,4,4,{6,1},{3,2}),14);
  const auto next=bind(8);
  record(r,next,expect(4,4,4,{0,7},{0,5}),20);
  auto b=order(next,Action::Reserve,121,Side::Buy,Offset::Open);
  b.lots=2;
  record(r,b,expect(6,4,4,{0,7,0,0,2},{0,5}),21);
  Event receipt{};
  receipt.action=Action::Receipt;
  receipt.scope=initial.scope; receipt.vendor=initial.vendor;
  receipt.segment=receipt.target=7; receipt.published=6;
  receipt.day=next.day; receipt.revision=group.revision; receipt.sequence=1;
  receipt.request=18;
  record(r,receipt,{},21);
  assert(!matched(r)); // half of a checkpoint
  Event mark{};
  mark.action=Action::Retire;
  mark.scope=next.scope; mark.vendor=next.vendor;
  mark.segment=8; mark.day=next.day; mark.target=7; mark.sequence=1;
  mark.revision=1; mark.request=18; mark.published=3;
  mark.margin=20; mark.fee=1; mark.lots=1; mark.state=10; // two minor units/tick
  mark.opening=4608; mark.ticks=101;
  auto live=expect(2,0,4,{0,7,0,0,2},{0,5});
  live.available=4608-204;
  record(r,mark,live,21);
  assert(matched(r));
  // A full order retained across a day boundary can still be corrected.
  auto tap=r;
  for (auto& row:tap) {
    row.input.vendor=Vendor::Tap;
    row.expected.shorts={};
    row.input.initial.short_today=row.input.initial.short_yesterday=0;
  }
  const auto convert=[](Event& x) {
    x.reference=Id("trader"); x.native_state='C'; x.state=1; x.target=U(Offset::Net);
  };
  assert(matched(tap));
  auto converted=Rows(tap.begin(),tap.begin()+8);
  convert(converted[1].input);
  auto blocked=converted;
  record(blocked,tap[8].input,tap[8].expected,21);
  rejected(blocked,9);
  auto final=order(tap.front().input,Action::Final,120,Side::Buy,Offset::Open);
  final.day=next.day;
  final.finality={701,4,3,true,true};
  record(converted,final,tap[7].expected,21);
  record(converted,final,tap[7].expected,21);
  record(converted,tap[8].input,tap[8].expected,21);
  assert(matched(converted));
  convert(tap[8].input);
  rejected(tap,9);
  tap[8].input=tap[7].input;
  tap[8].input.action=Action::QueryEvidence;
  tap[8].input.origin=Origin::Query;
  tap[8].expected=tap[7].expected;
  tap[10].expected=expect(0,0,4,{0,7},{});
  tap[10].expected.available=4608;
  assert(matched(tap));
  convert(tap[1].input);
  rejected(tap,11);
  const auto newer=bind(9);
  record(r,newer,live,22);
  auto unheld=expect(0,0,4,{0,7},{0,5});
  unheld.available=4608;
  b.action=Action::Withdraw;
  record(r,b,unheld,23);
  receipt.predecessor=7; receipt.scope=next.scope;
  receipt.segment=receipt.target=8;
  record(r,receipt,{},23);
  mark.scope=newer.scope; mark.target=8; mark.segment=9;
  mark.ticks=98; mark.opening=unheld.available=4584;
  record(r,mark,unheld,23);
  Session full(inputs,{},cut(r),r);
  full.advance(UINT64_MAX);
  assert(full.complete() && full.state()->notices_matched() &&
         full.state()->retired_through==8 && full.state()->consumer==18 &&
         full.state()->accounts.at(10).base==4584 && full.state()->orders.empty() &&
         full.state()->fills.empty() && full.state()->references.empty() &&
         full.state()->routes.size()==1 && full.state()->settled.at({10,7,99}).filled==4);
  auto stale=r;
  record(stale,raw,unheld,24);
  rejected(stale,16);
  auto bad=[&](U ordinal,auto corrupt) {
    auto wrong=r;
    corrupt(wrong[ordinal-1].input);
    rejected(wrong,ordinal);
  };
  bad(10,[](Event& e){++e.revision;});
  bad(10,[](Event& e){++e.predecessor;});
  bad(10,[](Event& e){++e.sequence;});
  bad(11,[](Event& e){++e.ticks;});
  bad(11,[](Event& e){++e.opening;});
  bad(11,[](Event& e){++e.margin;});
  bad(11,[](Event& e){++e.request;});
  bad(11,[](Event& e){++e.sequence;});
  bad(13,[](Event& e){--e.lots;});
  bad(14,[](Event& e){e.predecessor=0;});
  bad(15,[](Event& e){++e.opening;});
}

void notices() {
  auto b=bind();
  b.vendor=Vendor::Tap;
  Rows r;
  record(r,b,expect(0,0,0,{2,1},{3,2}),10);
  auto a=order(b,Action::Reserve,120,Side::Buy,Offset::Close);
  a.lots=4;
  const auto locked=expect(4,0,0,{2,1},{3,2,2,2});
  record(r,a,locked,11);
  a.action=Action::Submit;
  a.reference=Id("001"); a.event=602; a.ticks=100;
  record(r,a,locked,12);
  auto accepted=report(a,Action::Accepted,2,700);
  auto trade=report(a,Action::Fill,3,700,1);
  trade.execution=Id("E1"); trade.ticks=99;
  auto raw=trade;
  raw.action=Action::TradeNotice;
  raw.order=0;
  raw.reference={}; // TAP resolves the order from its system id.
  record(r,raw,locked,13);
  auto notice=accepted;
  notice.action=Action::OrderNotice;
  notice.order=0; notice.state=U(State::Working); notice.lots=4; notice.ticks=100;
  record(r,notice,locked,14);
  record(r,accepted,locked,14);
  assert(!matched(r));
  const auto partial=expect(4,1,1,{2,1},{3,1,2,1});
  record(r,trade,partial,14);
  assert(matched(r));
  const auto revised=expect(4,3,3,{2,1},{2,0,1,0});
  record(r,correction(trade,1,3,98),revised,15);
  record(r,raw,revised,16); // unchanged original after revision
  assert(matched(r));
  auto saved=prefix(r,6);
  Session resumed(inputs,{},cut(r),r);
  assert(resumed.resume_after(6,saved));
  resumed.advance(UINT64_MAX);
  assert(resumed.complete() && resumed.state()->notices_matched());
  const auto conflict=[&](auto fn) {
    auto bad=r;
    fn(bad.back().input);
    assert(!matched(bad));
  };
  conflict([](Event& e){e.reference=Id("wrong");});
  conflict([](Event& e){e.side=Side::Sell;});
  conflict([](Event& e){e.offset=Offset::Open;});
  conflict([](Event& e){e.execution=Id("other");});
  conflict([](Event& e){++e.server;});
  conflict([](Event& e){e.system=Id("other");});
  conflict([](Event& e){++e.ticks;});
  conflict([](Event& e){++e.lots;});
  for (auto action:{Action::Isolated,Action::Failure}) {
    auto failed=r;
    auto marker=raw;
    marker.action=action;
    record(failed,marker,revised,17);
    assert(!matched(failed));
  }
  auto wrong=r;
  wrong[4].input.offset=Offset::Open;
  assert(!matched(wrong));
  wrong=r;
  wrong[4].input.system=Id("other");
  assert(!matched(wrong));
  wrong=r;
  wrong[4].input.state=U(State::Pending);
  assert(!matched(wrong));
  wrong=r;
  for (auto& row:wrong) row.input.vendor=Vendor::Ctp;
  assert(!matched(wrong)); // no CTP reference
  wrong=r;
  wrong[3].input.action=wrong.back().input.action=Action::QueryEvidence;
  wrong[3].input.origin=wrong.back().input.origin=Origin::Query;
  assert(!matched(wrong));
  // An order status and a correction remain distinct evidence streams.
  auto cancel=order(b,Action::Cancel,120,Side::Buy,Offset::Close);
  cancel.cancel=cancel.event=401;
  record(r,cancel,revised,17);
  notice.state=U(State::Cancelled);
  notice.cumulative=3;
  record(r,notice,revised,18);
  assert(!matched(r));
  auto cancelled=report(a,Action::Cancelled,4,700,1);
  cancelled.cancel=cancel.cancel;
  record(r,cancelled,revised,18);
  assert(matched(r));
  r[r.size()-2].input.cumulative=2;
  assert(!matched(r));
}

// Venue-local correction numbers may coincide at distinct exchanges even
// with identical session numbers. Keep every stream's original fill intact.
void distinct_venues() {
  Rows rows;
  for (U i=0;i<2;++i) {
    auto b=bind(7,i);
    b.scope.account_id+=i;
    b.scope.venue_id+=i;
    record(rows,b,expect(0,0,0,{2,1},{3,2}),10);
    auto a=order(b,Action::Reserve,120+i,Side::Buy,Offset::Open);
    a.lots=1;
    auto pending=expect(1,0,0,{2,1,0,0,1},{3,2});
    record(rows,a,pending,10);
    a.action=Action::Submit;
    a.reference=Id("001"); a.event=602+i; a.ticks=100;
    record(rows,a,pending,10);
    record(rows,report(a,Action::Accepted,2,700+10*i),pending,10);
    auto fill=report(a,Action::Fill,3,700+10*i,1);
    fill.execution=Id("E1"); fill.ticks=99;
    auto filled=expect(1,1,1,{3,1},{3,2});
    record(rows,fill,filled,10);
    record(rows,correction(fill,1,1,98),filled,10);
  }
  Session s(inputs,{},cut(rows),rows);
  s.advance(UINT64_MAX);
  assert(s.complete() && s.state()->corrections.size()==2 && !s.state()->notices_matched());
}

// Two strategies share gross inventory and account risk. A rejected buy
// keeps its cash reservation even after position finality is proved.
void strategies() {
  Rows r;
  auto first=bind(),second=bind(7,1);
  constexpr Risk::Buckets shorts{3,2};
  record(r,first,expect(0,0,0,{2,1},shorts),100);
  auto a=order(first,Action::Reserve,100,Side::Sell,Offset::CloseToday);
  a.lots=2;
  auto locked=expect(2,0,0,{2,1,2},shorts);
  record(r,a,locked,101);
  record(r,second,locked,102);
  a.action=Action::Submit;
  a.reference=Id("A"); a.ticks=100; a.event=500;
  record(r,a,locked,103);
  record(r,report(a,Action::Accepted,2,800),locked,104);
  auto b=order(second,Action::Reserve,101,Side::Sell,Offset::CloseYesterday);
  b.lots=1;
  locked=expect(3,0,0,{2,1,2,1},shorts);
  record(r,b,locked,105);
  b.action=Action::Submit;
  b.reference=Id("B"); b.ticks=100; b.event=501;
  record(r,b,locked,106);
  auto ack=report(b,Action::Accepted,2,900);
  ack.system=Id("00002");
  record(r,ack,locked,107);
  auto bfill=report(b,Action::Fill,3,900,1);
  bfill.system=ack.system;
  bfill.execution=Id("B1"); bfill.ticks=101;
  record(r,bfill,expect(3,1,-1,{2,0,2},shorts),108);
  auto afill=report(a,Action::Fill,3,800,2);
  afill.execution=Id("A1"); afill.ticks=102;
  record(r,afill,expect(3,3,-3,{},shorts),109);
  auto bid=order(first,Action::Reserve,102,Side::Buy,Offset::Open);
  bid.lots=2;
  auto pending=expect(5,3,-3,{0,0,0,0,2},shorts);
  record(r,bid,pending,110);
  bid.action=Action::Submit;
  bid.event=502; bid.reference=Id("C"); bid.ticks=100;
  record(r,bid,pending,111);
  auto denied=report(bid,Action::Rejected,4,800);
  denied.system={};
  record(r,denied,pending,112);
  auto final=order(first,Action::Final,102,Side::Buy,Offset::Open);
  final.finality={802,0,4,true,true};
  record(r,final,expect(5,3,-3,{},shorts),113);
  Session s(inputs,{},cut(r),r);
  s.advance(UINT64_MAX);
  assert(s.complete() && s.state()->accounts.size()==1 && s.state()->orders.size()==3);
  auto bad=r;
  bad[5].input.offset=Offset::CloseToday;
  rejected(bad,6);
  bad=r;
  bad[6].input.reference=Id("A");
  rejected(bad,7);
  bad=r;
  bad[7].input.system=Id("00001");
  rejected(bad,8);
  bad=r;
  bad[9].input.execution=Id("B1");
  rejected(bad,10);
  bad=r;
  bad[10].input.lots=INT32_MAX;
  rejected(bad,11);
}

using Checkpoint=CounterCheckpointV1;
using Path=std::filesystem::path;
constexpr rt::ReplayManifestV1 native{group,CounterCodecV1::domain,CounterCodecV1::schema,1,2,3,4,5};
constexpr Checkpoint::Budget budget{64,1<<20};
constexpr U through=20,base=12;

// A Reserve carries the trader and the requested effect only when the
// trader opted into a TAP profile. Its reference is not the order reference.
void tap_intent(const Path& dir) {
  using Rule=Risk::CloseRule;
  const auto sample=[](Risk::Initial start,char product,U mode,Offset wanted,Offset actual,
                       Risk::Buckets shorts) {
    Rows rows;
    auto grant=bind();
    grant.vendor=Vendor::Tap;
    grant.initial=start;
    record(rows,grant,expect(0,0,0,{},{start.short_today,start.short_yesterday}),10);
    auto e=order(grant,Action::Reserve,101,Side::Buy,actual);
    e.lots=2; e.reference=Id("trader"); e.native_state=product;
    e.state=mode; e.target=U(wanted);
    record(rows,e,expect(2,0,0,{},shorts),11);
    return rows;
  };
  auto close=sample({0,0,3,2,Rule::YesterdayFirst},'C',1,Offset::Net,Offset::Close,{3,2,0,2});
  auto& e=close[1].input;
  assert(matched(close));
  CounterCodecV1 codec;
  Event decoded{};
  View view{};
  assert(codec.decode(codec.encode(e,close[1].expected),decoded,view) && decoded==e);
  auto bad=[&](auto change) {
    auto copy=close;
    change(copy[1].input);
    rejected(copy,2);
  };
  bad([](Event& x){x.reference={};});
  bad([](Event& x){x.native_state='N';});
  bad([](Event& x){x.native_state='X';});
  bad([](Event& x){x.state=3;});
  bad([](Event& x){x.state=0;});
  bad([](Event& x){x.state=2;});
  bad([](Event& x){x.target=U(Offset::Close);});
  bad([](Event& x){x.target=U(Offset::Net)+(U(1)<<32);});
  auto ctp=close;
  for (auto& row:ctp) row.input.vendor=Vendor::Ctp;
  rejected(ctp,2);
  e.native_state='T';
  assert(matched(close));
  auto mixed=close;
  mixed[0].input.initial.long_today=mixed[0].expected.longs.today=1;
  rejected(mixed,2);
  auto held=close;
  held[1].input.state=0; held[1].input.target=U(Offset::Close);
  held[1].input.native_state='C';
  auto pending=e;
  pending.order++; pending.native_state='C';
  record(held,pending,expect(4,0,0,{},{3,2,2,2}),12);
  rejected(held,3);
  e.target=U(Offset::Close);
  for (U mode:{0,2}) {
    e.state=mode;
    assert(matched(close));
  }
  bad([](Event& x){x.target=U(Offset::Open);});
  bad([](Event& x){x.lots=3;}); // T close cannot also consume today's position.
  auto today=sample({0,0,3,0,Rule::YesterdayFirst},'T',1,Offset::Net,Offset::CloseToday,{3,0,2});
  assert(matched(today));
  today[1].input.native_state='C';
  rejected(today,2);
  auto net=sample({0,0,3,0,Rule::NetYesterdayFirst},'N',2,Offset::CloseToday,Offset::Net,{3,0,2});
  assert(matched(net));
  net[1].input.target=U(Offset::Open);
  rejected(net,2);
  net[1].input.target=U(Offset::Close);
  assert(matched(net));
  net[1].input.lots=4;
  rejected(net,2);
  auto open=sample({0,0,0,0,Rule::NetYesterdayFirst},'N',2,Offset::Open,Offset::Net,{});
  open[1].expected.longs.pending_open=2;
  assert(matched(open));
  open[0].input.initial.close_rule=Rule::Explicit;
  auto& buy=open[1].input;
  buy.state=1; buy.target=U(Offset::Net); buy.native_state='T'; buy.offset=Offset::Open;
  assert(matched(open));
  auto ordinary=order(open[0].input,Action::Reserve,102,Side::Buy,Offset::Open);
  ordinary.lots=2;
  auto busy=open;
  record(busy,ordinary,expect(4,0,0,{0,0,0,0,4},{}),12);
  rejected(busy,3);
  auto withdraw=order(open[0].input,Action::Withdraw,101,Side::Buy,Offset::Open);
  withdraw.lots=2;
  record(open,withdraw,open.front().expected,12);
  record(open,ordinary,expect(2,0,0,{0,0,0,0,2},{}),13);
  assert(matched(open));
  for (const auto& rows:{busy,open}) {
    const auto name=rows.size()==3 ? "exclusive" : "released";
    const auto file=dir/name,image=dir/(std::string(name)+"-image");
    CounterJournalV1 journal(native,64,file);
    for (const auto& row:rows) assert(journal.append(row.input,row.expected,row.owner_ns));
    const auto seal=journal.finish().seal.value();
    const auto receipt=Checkpoint::create(file,native,seal,2,image,budget).value();
    const auto restored=Checkpoint::recover(file,native,seal,budget,image,&receipt);
    if (rows.size()==3) assert(!restored.complete && restored.transitions==0);
    else assert(restored.complete && restored.transitions==2);
  }
}

// A net fill can consume both date buckets and open the opposite side.
// Preserve competing reservations across a reversal and a day boundary.
void tap_net(const Path& dir) {
  const auto account=[](U segment) {
    auto e=bind(segment);
    e.vendor=Vendor::Tap;
    e.initial={0,0,1,2,Risk::CloseRule::NetYesterdayFirst};
    return e;
  };
  Rows r;
  const auto grant=account(7);
  record(r,grant,expect(0,0,0,{},{1,2}),10);
  auto a=order(grant,Action::Reserve,120,Side::Buy,Offset::Net);
  a.lots=5;
  record(r,a,expect(5,0,0,{0,0,0,0,2},{1,2,1,2}),11);
  auto other=order(grant,Action::Reserve,121,Side::Sell,Offset::Net);
  other.lots=2;
  const auto waiting=expect(7,0,0,{0,0,0,0,2},{1,2,1,2,2});
  record(r,other,waiting,12);
  auto accept=[&](Event& x,U now,U first,const View& view) {
    x.action=Action::Submit;
    x.event=602; x.ticks=100; x.reference=Id("001");
    record(r,x,view,now);
    const auto accepted=report(x,Action::Accepted,2,first);
    auto notice=accepted;
    notice.action=Action::OrderNotice;
    notice.order=0; notice.state=U(State::Working);
    notice.lots=x.lots; notice.ticks=x.ticks;
    record(r,notice,view,now);
    record(r,accepted,view,now);
  };
  accept(a,13,700,waiting);
  auto execution=[&](Event e,U now,const View& v) {
    auto raw=e;
    raw.action=Action::TradeNotice;
    raw.reference={};
    raw.order=0;
    const auto previous=r.back().expected;
    record(r,raw,previous,now);
    record(r,e,v,now);
  };
  auto buy=report(a,Action::Fill,3,700,4);
  buy.execution=Id("E1"); buy.ticks=99;
  execution(buy,14,expect(7,4,4,{1,0,1,0,1},{0,0,0,0,1}));
  const auto flip=r.size();
  record(r,correction(buy,1,1,98),expect(7,1,1,{0,0,0,0,2},{1,1,1,1,2}),15);
  record(r,correction(buy,2,5,98),expect(7,5,5,{2,0,2},{}),16);
  other.action=Action::Withdraw;
  record(r,other,expect(5,5,5,{2},{}),17);
  const auto next=account(8);
  record(r,next,expect(5,5,5,{0,2},{}),20);
  auto b=order(next,Action::Reserve,122,Side::Sell,Offset::Net);
  b.lots=4;
  const auto sell=expect(9,5,5,{0,2,0,2},{0,0,0,0,2});
  record(r,b,sell,21);
  accept(b,22,800,sell);
  auto sale=report(b,Action::Fill,3,800,1);
  sale.execution=Id("E1"); sale.ticks=101;
  const auto partial=expect(9,6,4,{0,1,0,1},{0,0,0,0,2});
  execution(sale,23,partial);
  buy.day=next.day;
  record(r,correction(buy,3,1,98),expect(9,2,0,{0,0,0,0,1},{1,2,1,2,3}),24);
  auto late=report(a,Action::Fill,4,700,4);
  late.day=next.day; late.execution=Id("E2"); late.ticks=99;
  execution(late,25,partial);
  assert(matched(r));

  auto bad=r;
  bad[0].input.vendor=Vendor::Ctp;
  rejected(bad,1);
  bad=r;
  bad[0].input.initial.long_today=1;
  rejected(bad,1);
  bad=r;
  bad[0].input.initial.short_yesterday=UINT64_MAX;
  rejected(bad,1);
  bad=r;
  bad[0].input.initial={UINT64_MAX,0,0,0,Risk::CloseRule::NetYesterdayFirst};
  bad[0].expected=expect(0,0,0,{UINT64_MAX},{});
  rejected(bad,2);
  for (auto offset:{Offset::Unknown,Offset::Open,Offset::Close,Offset::CloseToday,Offset::CloseYesterday}) {
    bad=r;
    bad[1].input.offset=offset;
    rejected(bad,2);
  }
  for (auto rule:{Risk::CloseRule::Explicit,Risk::CloseRule::YesterdayFirst,Risk::CloseRule::TodayFirst}) {
    bad=r;
    bad[0].input.initial.close_rule=rule;
    rejected(bad,2);
  }
  bad=r;
  bad[flip-1].input.offset=Offset::Unknown;
  rejected(bad,flip);
  bad=r;
  bad[flip-1].input.side={};
  rejected(bad,flip);
  bad=r;
  bad[flip-2].input.offset=Offset::Open;
  assert(!matched(bad));
  bad=r;
  ++bad[flip].expected.shorts.yesterday;
  rejected(bad,flip+1,"shorts.yesterday");

  // After a buy, the position has room for one more sell but the day's
  // sell volume plus the two pending sells has already reached UINT64_MAX.
  auto high=Rows(r.begin(),r.begin()+flip);
  constexpr U top=UINT64_MAX-2;
  high[0].input.initial={0,0,top,0,Risk::CloseRule::NetYesterdayFirst};
  high[0].expected=expect(0,0,0,{},{top});
  high[1].expected=expect(5,0,0,{},{top,0,5});
  for (U i=2;i+1<flip;++i) high[i].expected=expect(7,0,0,{},{top,0,5,0,2});
  high.back().expected=expect(7,4,4,{},{top-4,0,1,0,2});
  assert(matched(high));
  auto extra=high[2].input;
  extra.order=122; extra.lots=1;
  record(high,extra,expect(8,4,4,{},{top-4,0,1,0,3}),15);
  rejected(high,flip+1);

  // At 'flip' yesterday's shorts are invisible but their origin must
  // survive the checkpoint so the correction restores the right buckets.
  auto& annotated=r[1].input;
  annotated.reference=Id("trader");
  annotated.native_state='N'; annotated.state=1; annotated.target=U(Offset::Net);
  const auto file=dir/"net-log",image=dir/"net-image",tail=dir/"net-tail";
  CounterJournalV1 journal(native,64,file);
  for (const auto& row:r) assert(journal.append(row.input,row.expected,row.owner_ns));
  const auto seal=journal.finish().seal.value();
  const auto receipt=Checkpoint::create(file,native,seal,flip,image,budget,tail).value();
  const auto restored=Checkpoint::recover(tail,native,seal,budget,image,&receipt);
  const auto full=Checkpoint::recover(file,native,seal,budget);
  assert(restored.complete && full.complete && restored.transitions==r.size()-flip &&
         restored.state==full.state && full.state.notices_matched());
}

void wait_image(const CounterSnapshotV1& service,U ordinal) {
  using namespace std::chrono_literals;
  const auto deadline=std::chrono::steady_clock::now()+10s;
  while (service.completed()!=ordinal && std::chrono::steady_clock::now()<deadline)
    std::this_thread::sleep_for(1ms);
  assert(service.completed()==ordinal);
}

// Pin the first two batches to rows [1] and [2,base]. A physically readable
// second batch must not become a checkpoint before its own sync succeeds.
void pending_image(const Path& dir,const Rows& rows,bool fail) {
  using namespace std::chrono_literals;
  struct Gate {
    std::binary_semaphore entered{0},resume{0};
    unsigned batch{};
    bool fail{};
    static int sync(void* context,int fd) noexcept {
      auto& gate=*static_cast<Gate*>(context);
      if (++gate.batch<=2) {
        gate.entered.release();
        assert(gate.resume.try_acquire_for(30s));
        if (gate.batch==2 && gate.fail) { errno=EIO; return -1; }
      }
      return ::fsync(fd);
    }
  } gate;
  gate.fail=fail;
  assert(std::filesystem::create_directory(dir));
  const auto file=dir/"native",image=dir/"public",tail=dir/"tail";
  CounterJournalV1 log(native,64,file,{&gate,nullptr,Gate::sync});
  CounterSnapshotV1 service(log,native,budget,file,dir);
  const auto append=[&](U i) {
    assert(log.append(rows[i].input,rows[i].expected,rows[i].owner_ns));
  };
  append(0);
  assert(gate.entered.try_acquire_for(10s));
  for (U i=1;i<base;++i) append(i);
  gate.resume.release();
  assert(gate.entered.try_acquire_for(10s));
  const auto observed=rt::verified_file_cut_v1(file).value();
  assert(observed.length==base*(rt::owner_frame_header_and_trailer_v1+8*CounterCodecV1::width));
  assert(log.progress().confirmed==1 && service.request(1));
  wait_image(service,1);
  assert(service.request(base) && service.completed()==1);
  if (!fail) for (U i=base;i<through;++i) append(i);
  gate.resume.release();
  const auto result=log.finish();
  if (fail) {
    assert(!result.seal && log.failed() && log.progress().confirmed==1);
    const auto gap=log.diagnostic().uncertain;
    assert(gap && gap->first==2 && gap->last==base);
    // A cut inferred from the fully written bytes cannot substitute for a seal.
    assert(!service.finalize({native,log.cut(),observed},image,tail));
    assert(service.completed()==1 && service.images()==1);
    assert(!std::filesystem::exists(image) && !std::filesystem::exists(tail));
    return;
  }
  assert(result.seal && log.progress().verified==through);
  const auto receipt=service.finalize(*result.seal,image,tail);
  assert(receipt && receipt->ordinal==base && service.images()==2);
  const auto restored=Checkpoint::recover(tail,native,*result.seal,budget,image,&*receipt);
  const auto full=Checkpoint::recover(file,native,*result.seal,budget);
  assert(restored.complete && full.complete && restored.transitions==through-base &&
         restored.state==full.state);
}

void subprocess(const Path& dir) {
  rt::ReplaySealV1 seal{native,{group,through,0},{}};
  Checkpoint::Receipt receipt;
  auto& f=seal.file;
  auto& c=receipt.checkpoint;
  std::ifstream src(dir/"pins");
  assert(src>>f.device>>f.inode>>f.length>>f.crc32>>f.file_size
            >>receipt.ordinal>>c.device>>c.inode>>c.length>>c.crc32>>c.file_size);
  assert(!std::filesystem::exists(dir/"log"));
  auto result=Checkpoint::recover(dir/"tail",native,seal,budget,dir/"image",&receipt);
  assert(result.complete && !result.difference && result.transitions==through-base);

  auto rows=lifecycle(false);
  Session expected(inputs,{},{group,through,0},std::span{rows}.first(through));
  expected.advance(UINT64_MAX);
  assert(expected.complete() && result.state==*expected.state());
}
void checkpoint(const char* self) {
  char tmp[]="/tmp/counter-restart-XXXXXX";
  const Path dir=mkdtemp(tmp);
  const auto file=dir/"log",image=dir/"image";
  auto rows=lifecycle(false);
  tap_intent(dir);
  tap_net(dir);
  pending_image(dir/"blocked",rows,false);
  pending_image(dir/"failed",rows,true);
  CounterJournalV1 journal(native,64,file);
  for (U i=0;i<through;++i) assert(journal.append(rows[i].input,rows[i].expected,rows[i].owner_ns));
  const auto seal=journal.finish().seal.value();
  const auto tail=dir/"tail";
  const auto receipt=Checkpoint::create(file,native,seal,base,image,budget,tail).value();
  assert(!Checkpoint::recover(file,native,seal,budget,image,&receipt).complete);
  auto full=Checkpoint::recover(file,native,seal,budget);
  auto restored=Checkpoint::recover(tail,native,seal,budget,image,&receipt);
  assert(full.complete && restored.complete && full.transitions==through && full.state==restored.state);
  {
    CounterResourcesV1::Plan plan{3,8192,64,4096,384,budget};
    CounterResourcesV1 process(1ULL<<30,1ULL<<30);
    const auto held=process.admit(plan);
    assert(held);
    CounterResourcesV1 shared(held.memory_bytes,held.disk_bytes);
    {
      const auto first=shared.admit(plan);
      assert(first && !shared.readers().available() && !shared.storage_left());
      assert(!shared.admit(plan) && !shared.readers().reserve(1));
    }
    assert(shared.admit(plan));
    CounterResourcesV1 short_disk(held.memory_bytes,held.disk_bytes-1);
    assert(!short_disk.admit(plan) && short_disk.readers().available()==held.memory_bytes);
    plan.segments=UINT64_MAX;
    assert(!shared.admit(plan));
  }
  {
    // No scratch copy may be created, overwritten or unlinked. A foreign
    // entry in the old scratch namespace is not part of the snapshot.
    const auto sentinel=dir/"prefix-12";
    std::ofstream(sentinel)<<"unrelated";
    const auto held=rt::verified_file_cut_v1(sentinel);
    assert(held);
    CounterSnapshotV1 service(journal,native,budget,file,dir);
    for (U n:{base-2,base,base+2}) {
      assert(service.request(n) && !service.request(n));
      wait_image(service,n);
    }
    assert(!std::filesystem::exists(dir/"image-10") && rt::verified_file_cut_v1(sentinel)==held);
    std::filesystem::resize_file(dir/"image-14",1);
    const auto good=service.finalize(seal,dir/"safe",dir/"remaining");
    assert(good && good->ordinal==base && service.images()==3);
    Checkpoint::Progress progress;
    progress.cancel=true;
    auto interrupted=Checkpoint::recover(dir/"remaining",native,seal,budget,dir/"safe",&*good,&progress);
    assert(!interrupted.complete && interrupted.difference.field=="cancelled" &&
           interrupted.state.orders.empty() && progress.total==through-base);
    progress.cancel=false;
    auto retry=Checkpoint::recover(dir/"remaining",native,seal,budget,dir/"safe",&*good,&progress);
    assert(retry.complete && retry.state==full.state && progress.applied==through-base);
    auto wrong=seal;
    ++wrong.file.crc32;
    assert(!service.finalize(wrong,dir/"wrong",dir/"bad-tail"));
  }
  {
    // All pins (including the byte length and CRC) can match the final
    // source. A worker image is still not a public recovery receipt.
    const auto complete=dir/"complete";
    assert(std::filesystem::create_directory(complete));
    CounterSnapshotV1 service(journal,native,budget,file,complete);
    assert(service.request(through));
    assert(!service.finalize(seal,complete/"safe",complete/"tail") && service.completed()==through);
    const auto interim=complete/("image-"+std::to_string(through));
    const Checkpoint::Receipt speculative{through,rt::verified_file_cut_v1(interim).value()};
    assert(!Checkpoint::recover(file,native,seal,budget,interim,&speculative).complete);
  }
  {
    // The seen extent may exceed the requested cut. A shorter, internally
    // consistent seal must not turn that observation into a successful rewind.
    const auto shrink=dir/"shrink",source=shrink/"native";
    assert(std::filesystem::create_directory(shrink));
    CounterJournalV1 log(native,64,source);
    for (U i=0;i<through;++i) assert(log.append(rows[i].input,rows[i].expected,rows[i].owner_ns));
    auto earlier=log.finish().seal.value();
    CounterSnapshotV1 service(log,native,budget,source,shrink);
    assert(service.request(base));
    wait_image(service,base);
    earlier.cut.attempted=base+2;
    std::filesystem::resize_file(source,earlier.file.length/through*earlier.cut.attempted);
    earlier.file=rt::verified_file_cut_v1(source).value();
    assert(!service.finalize(earlier,shrink/"safe",shrink/"tail"));
    assert(!std::filesystem::exists(shrink/"safe") && !std::filesystem::exists(shrink/"tail"));
  }
  assert(full.peak_entries && full.peak_orders);
  auto bounded=budget;
  bounded.index_entries=full.peak_entries;
  assert(Checkpoint::recover(file,native,seal,bounded).complete);
  --bounded.index_entries;
  auto exceeded=Checkpoint::recover(file,native,seal,bounded);
  assert(!exceeded.complete && exceeded.difference.field=="index_budget" && exceeded.state.orders.empty());
  bounded.index_entries=1;
  assert(!Checkpoint::recover(tail,native,seal,bounded,image,&receipt).complete);
  assert(!Checkpoint::create(file,native,seal,base,dir/"limit",bounded));
  assert(std::filesystem::file_size(tail)*through==seal.file.length*(through-base));
  std::filesystem::rename(file,dir/"cold");
  const auto& f=seal.file;
  const auto& c=receipt.checkpoint;
  {
    std::ofstream dest(dir/"pins");
    dest<<f.device<<' '<<f.inode<<' '<<f.length<<' '<<f.crc32<<' '<<f.file_size<<' '
        <<receipt.ordinal<<' '<<c.device<<' '<<c.inode<<' '<<c.length<<' '<<c.crc32<<' '<<c.file_size;
    assert(dest);
  }
  const auto child=::fork();
  assert(child>=0);
  if (!child) {
    ::execl(self,self,"--restore",dir.c_str(),static_cast<char*>(nullptr));
    ::_exit(127);
  }
  int status{};
  assert(::waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
  std::filesystem::rename(dir/"cold",file);
  assert(!Checkpoint::create(file,native,seal,base,image,budget));
  assert(!Checkpoint::create(file,native,seal,base,dir/"tiny",{64,32}));
  auto stale=receipt;
  --stale.ordinal;
  assert(!Checkpoint::recover(tail,native,seal,budget,image,&stale).complete);
  assert(!Checkpoint::recover(tail,native,seal,{through-1,1<<20},image,&receipt).complete);
  auto wrong=native;
  ++wrong.scope.generation;
  assert(!Checkpoint::recover(tail,wrong,seal,budget,image,&receipt).complete);
  {
    rt::HotPathIoScopeV1 hot;
    assert(!Checkpoint::recover(tail,native,seal,budget,image,&receipt).complete);
    assert(!Checkpoint::create(file,native,seal,base,dir/"hot",budget));
  }
  const auto length=std::filesystem::file_size(tail);
  {
    std::fstream data(tail,std::ios::binary|std::ios::in|std::ios::out);
    data.put('X');
  }
  auto corrupted=Checkpoint::recover(tail,native,seal,budget,image,&receipt);
  assert(!corrupted.complete && corrupted.difference.ordinal==base+1 && corrupted.state.orders.empty());
  std::filesystem::resize_file(tail,length-1);
  assert(!Checkpoint::recover(tail,native,seal,budget,image,&receipt).complete);
  const auto second=dir/"standalone";
  const auto original=Checkpoint::create(file,native,seal,base,second,budget).value();
  assert(Checkpoint::recover(file,native,seal,budget,second,&original).state==full.state);
  std::filesystem::resize_file(second,original.checkpoint.length-1);
  assert(!Checkpoint::recover(file,native,seal,budget,second,&original).complete);
  std::filesystem::resize_file(file,f.length-1);
  auto failed=Checkpoint::recover(file,native,seal,budget);
  assert(!failed.complete && failed.state.orders.empty());
  std::filesystem::remove_all(dir);
}
}
int main(int argc,char** argv) {
  if (argc==3 && std::string_view(argv[1])=="--restore") { subprocess(argv[2]);return 0; }
  checkpoint(argv[0]);
  const auto fill_first=lifecycle(false),cancel_first=lifecycle(true);
  paced(fill_first);
  paced(cancel_first);
  differences(fill_first,cancel_first);
  strategies();
  notices();
  handoff();
  distinct_venues();
}

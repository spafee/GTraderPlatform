#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include "counter_live_query_v1.hpp"
#include <gtrader/execution_projection/counter_parent_allocation_v1.hpp>
#include <gtrader/execution_projection/counter_recovery_v1.hpp>
#include <gtrader/execution_projection/counter_strategy_directory_v1.hpp>
#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <semaphore>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace {
using namespace gtrader;
using namespace execution_projection;
using Receive=SimulatedCounterV1::Receive;
using Word=std::uint64_t;
using Fact=MemoryRouteFactV1;
using Kind=MemoryRouteKindV1;
using State=CounterOrderStatusV1;
using Status=InMemoryExecutionStatusV1;
using Result=MemoryRecoveryV1;
using Allocation=CounterParentAllocationV1;
constexpr auto buy=contracts::Side::Buy;
constexpr MemoryScopeV1 scope{1,10,7,99,31,90,7,42,20241128,300,20,3,7};
constexpr CounterQueryScopeV1 account{1,10,7,99,20241128,31,90,7,42};
constexpr CounterReferenceRangeV1 range{scope,5,100000000000ULL,64,65,301,902,1,802,86};
constexpr CounterReferenceRangeV1 strategy_range{scope,5,100000000000ULL,64,65,301,902,1,802,86,2};
constexpr CounterReferenceRangeV1 pooled_range{scope,5,100000000000ULL,64,65,301,902,1,802,86,2,false,true};
constexpr CounterReferenceRangeV1 dense_pooled_range{
    scope,5,100000000000ULL,64,65,301,902,1,802,86,2,true,true};
constexpr std::array<CounterStrategyInstanceV1,2> strategies{{{11,101,4},{17,202,9}}};

auto directory(const test::MemoryFixture& f,const CounterReferenceRangeV1& numbers,int variant=1) {
  auto entries=strategies;
  if (variant==2) ++entries[1].revision;
  if (variant==3) ++entries[1].instance;
  auto result=CounterStrategyDirectoryV1::make(numbers,3,7,entries,f.slots);
  assert(result);
  return result;
}

auto allocation(int variant=1) {
  std::array<Allocation::Parent,2> parents{{{7001,strategies[0],8},{7002,strategies[1],3}}};
  std::array<Allocation::Child,2> children{{
    {0,strategies[1],{{7001,2},{7002,2}}},
    {1,strategies[0],{{7001,4}}}
  }};
  if (variant==2) {
    ++parents[1].owner.revision;
    children[0].route=parents[1].owner;
  }
  if (variant==3) children[0].shares={{7001,1},{7002,3}};
  auto result=Allocation::make(parents,children);
  assert(result);
  return result;
}

auto session(const test::MemoryFixture& f) {
  return InMemoryExecutionV1(f.scope,8,f.stream,31,f.initial,f.orders,f.slots,24,
                             f.strategy,f.reference,MemoryProtectionV1{20241128,0,0,5});
}

void publish(const Fact& order,Word ref) {
  assert(!runtime::HotPathIoScopeV1::active());
  assert(order.kind==Kind::Submit && order.plan.side==buy);
  std::cout<<"BUY "<<ref<<' '<<order.plan.lots
           <<' '<<order.plan.limit_price_ticks<<'\n';
}

void publish(const Fact& order) { publish(order,range.reference(order).value()); }

// Carry the gateway's original decision times alongside the normalized fact.
// The last field is the first hop on the shared virtual clock, never wall time.
void publish_command(const Fact& item,Word original,const MemoryDispatchTimeV1& timing,
                     Word first_hop) {
  assert(!runtime::HotPathIoScopeV1::active());
  assert(item.kind==Kind::Submit || item.kind==Kind::CancelRequest);
  const auto& p=item.plan;
  std::cout<<"ORDER "<<static_cast<unsigned>(item.kind)<<' '<<item.quote_sequence<<' '
           <<item.event_id<<' '<<item.cancel_request_id<<' '<<p.plan_id<<' '<<p.intent_id
           <<' '<<p.tenant_id<<' '<<p.account_id<<' '<<p.order_id<<' '<<p.order_revision
           <<' '<<p.reservation_id<<' '<<p.venue_id<<' '<<p.instrument_id<<' '<<p.lots
           <<' '<<p.risk_token<<' '<<static_cast<unsigned>(p.side)<<' '<<p.limit_price_ticks
           <<' '<<p.expected_venue_session_id<<' '<<original
           <<" CLOCK "<<timing.exchange_ns<<' '<<timing.receive_ns<<' '<<timing.evaluated_ns
           <<' '<<timing.max_age_ns<<' '<<first_hop<<'\n';
}

auto start_sender(const test::MemoryFixture& f,InMemoryExecutionV1& owner,
                  SimulatedCounterV1& gateway,Fact& first,Fact& second,
                  const std::shared_ptr<const CounterStrategyDirectoryV1>& installed={},
                  const std::shared_ptr<const Allocation>& plan={}) {
  SimulatedCounterV1 empty(scope,8,64,512);
  assert(empty.fence_and_close({0,0,1,0,account}));
  assert(owner.start_empty(empty,99)==Result::Ready);
  const auto permit=owner.bind_gateway(gateway,installed,plan);
  const auto route=[&](const auto& quote,Word now,Fact& order,std::size_t lane) {
    return installed ? owner.try_route(quote,now,order,{lane,strategies[lane]})
                     : owner.try_route(quote,now,order);
  };
  assert(permit && range.matches(scope,5,f.strategy.max_sequence,f.slots));
  Fact none{};
  auto quiet=f.quote(2);
  quiet.ask_ticks=105;
  assert(route(f.quote(1),105,first,1)==Status::HandedOff);
  assert(route(quiet,106,none,1)==Status::NoSignal);
  assert(route(f.quote(3),107,second,0)==Status::HandedOff);
  auto last=f.quote(4);
  last.ask_ticks=105;
  assert(route(last,108,none,0)==Status::NoSignal);
  assert(owner.reserved_lots()==8 && !owner.delivered() && owner.pending()==2);
  return std::pair{permit,last};
}

// No consumer or local prefix. Test transport runs outside the owner calls.
[[noreturn]] void trade(bool cancel,std::string_view mode,
                        const std::shared_ptr<const CounterStrategyDirectoryV1>& installed,
                        const std::shared_ptr<const Allocation>& plan) {
  ::alarm(20);
  test::MemoryFixture f;
  SimulatedCounterV1 gateway(scope,8,64,512);
  auto owner=session(f);
  std::array<Fact,3> sent{};
  const auto [permit,last]=start_sender(f,owner,gateway,sent[0],sent[1],installed,plan);
  if (cancel) assert(owner.try_cancel(86,91,sent[2])==Status::CancelRequested);
  const std::size_t count=cancel?3:2;
  assert(owner.reserved_lots()==8 && !owner.delivered() && owner.pending()==count);
  std::array<Fact,3> received{};
  std::array<Word,3> references{};
  std::array<MemoryDispatchTimeV1,3> times{};
  constexpr Word first_hop=108;
  std::thread venue([&] {
    Fact none{};
    assert(gateway.bind_receiver(permit));
    if (installed) assert(gateway.try_receive(108,none)==Receive::Rejected);
    for (std::size_t i=0;i<count;++i)
      assert(gateway.try_receive(first_hop,received[i],installed ? &references[i] : nullptr,&times[i])==Receive::Accepted);
    Word extra{};
    assert(received==sent && gateway.try_receive(108,none,installed ? &extra : nullptr)==Receive::Empty);
  });
  venue.join();
  if (mode=="abrupt") {
    // No last quote, request list, report receipt or sidecar is exported.
    assert(!owner.delivered() && owner.pending()==2);
    for (std::size_t i=0;i<count;++i)
      publish_command(received[i],range.reference(received[i]).value(),times[i],first_hop);
    std::cout.flush();
    for (;;) ::pause();
  }
  if (installed) {
    // Both buys look alike. Only the original client number crosses the
    // venue boundary with each order. No ISSUE list or private stream.
    publish(received[0],references[0]);
    publish(received[1],references[1]);
    if (cancel) {
      assert(references[2]==references[0] && received[2].kind==Kind::CancelRequest);
      std::cout<<"CANCEL "<<references[2]<<' '<<received[2].cancel_request_id<<'\n';
    }
    assert(!owner.delivered() && owner.pending()==count);
    std::cout.flush();
    for (;;) ::pause();
  }
  // The issuer uses the sender's observations. Venue rows come from the receiver.
  std::cout<<"QUOTE "<<last.sequence<<' '<<last.receive_time_ns<<'\n';
  publish(received[0]);
  publish(received[1]);
  if (cancel) {
    assert(received[2].kind==Kind::CancelRequest && received[2].plan==received[0].plan);
    std::cout<<"CANCEL "<<range.reference(received[0]).value()<<'\n';
  }
  // In the gap case the venue has both orders but only the first number
  // has reached the external observer when the trader is terminated.
  std::cout<<"ISSUE "<<sent[2].cancel_request_id<<' '<<range.reference(sent[0]).value();
  if (mode!="gap") std::cout<<' '<<range.reference(sent[1]).value();
  std::cout<<std::endl;
  for (;;) ::pause();
}

void setup(CounterAuthorityV1&,const test::MemoryFixture&);

void publish_binding(std::string_view tag,const std::string& receipt) {
  constexpr char hex[]="0123456789abcdef";
  assert(!receipt.empty());
  std::cout<<tag<<' ';
  for (unsigned char c:receipt) std::cout<<hex[c>>4]<<hex[c&15];
  std::cout<<std::endl;
}

void supervise(std::string_view mode) {
  bool cancel=mode=="cancel";
  std::shared_ptr<const CounterStrategyDirectoryV1> installed;
  std::shared_ptr<const Allocation> plan;
  const bool dense=mode=="dense_allocation_source";
  if (mode=="strategy_source" || mode=="allocation_source" || dense) {
    // The independent issuer retains exact receipts before the trader
    // starts. The sender uses those same immutable inputs after fork.
    test::MemoryFixture f;
    const auto& numbers=dense ? dense_pooled_range :
                        mode=="allocation_source" ? pooled_range : strategy_range;
    installed=directory(f,numbers);
    publish_binding("DIR",installed->binding());
    if (numbers.pooled) {
      CounterAuthorityV1 a;
      setup(a,f);
      plan=allocation();
      publish_binding("PLAN",counter_parent_binding_v1(a.account,*installed,*plan));
    }
    std::string ack;
    assert(std::cin>>ack && (ack=="INSTALLED" || (plan && ack=="INSTALLED_CANCEL")));
    cancel=ack=="INSTALLED_CANCEL";
  }
  const auto pid=::fork();
  assert(pid>=0);
  if (!pid) trade(cancel,mode,installed,plan);
  std::string command;
  std::cin>>command;
  int status{};
  assert(::kill(pid,SIGKILL)==0 && ::waitpid(pid,&status,0)==pid);
  assert(command=="STOP" && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
  std::cout<<"REAPED"<<std::endl;
}

void expect(std::string_view tag) {
  std::string input;
  assert(std::cin>>input && input==tag);
}

// Control-plane heartbeats never run in a quote, command or report call.
std::string live_action() {
  std::string action;
  while (std::cin>>action && action=="PING") {
    Word token{};
    assert(std::cin>>token && token);
    std::cout<<"PONG "<<token<<std::endl;
  }
  assert(action=="RESUME" || action=="STOP");
  return action;
}

// Only the downstream receiver knows the sender has been superseded. The
// original owner and its bound gateway remain live, without a sidecar.
void live() {
  test::MemoryFixture f;
  SimulatedCounterV1 gateway(scope,8,64,512);
  auto owner=session(f);
  Fact first{},second{},fill{},fresh{},cancel{};
  const auto [permit,last]=start_sender(f,owner,gateway,first,second);
  std::binary_semaphore recorded{0},resumed{0};
  std::thread venue([&] {
    assert(gateway.bind_receiver(permit));
    const auto receive_pair=[&](Word now,const Fact& a,const Fact& b) {
      Fact one{},two{},extra{};
      MemoryDispatchTimeV1 t1{},t2{};
      assert(gateway.try_receive(now,one,nullptr,&t1)==Receive::Accepted && one==a);
      assert(gateway.try_receive(now,two,nullptr,&t2)==Receive::Accepted && two==b && gateway.try_receive(now,extra)==Receive::Empty);
      publish_command(one,range.reference(one).value(),t1,now);
      publish_command(two,range.reference(two.kind==Kind::Submit?two:second).value(),t2,now);
      std::cout.flush();
    };
    receive_pair(108,first,second);
    expect("CONFIRMED");
    std::string id;
    assert(std::cin>>id && id=="T1");
    const Word execution=(Word(id[0])<<8)|Word(id[1]);
    fill={0,Kind::Fill,first.plan,first.quote_sequence,2,1001,execution,0,4,99};
    assert(gateway.record(scope,fill));
    recorded.release();
    resumed.acquire();
    if (fresh!=Fact{}) receive_pair(109,fresh,cancel);
  });
  recorded.acquire();
  assert(owner.try_report(scope,fill)==Status::ReportApplied);
  assert(owner.position_lots()==4 && owner.reserved_lots()==4 &&
         !owner.delivered() && owner.pending()==3);
  std::cout<<"LIVE "<<last.sequence<<' '<<last.receive_time_ns<<std::endl;
  const auto action=live_action();
  if (action=="RESUME") {
    assert(owner.try_route(f.quote(5),109,fresh)==Status::HandedOff);
    assert(owner.try_cancel(second.plan.plan_id,91,cancel)==Status::CancelRequested);
  }
  resumed.release();
  venue.join();
  if (action=="RESUME") {
    assert(owner.healthy() && owner.reserved_lots()==8 && !owner.delivered() && owner.pending()==5);
    std::cout<<"PENDING"<<std::endl;
    assert(live_action()=="STOP");
  } else assert(owner.healthy() && owner.reserved_lots()==4 && owner.pending()==3);
  assert(owner.retire_gateway() && !owner.delivered());
  std::cout<<"STOPPED"<<std::endl;
}

void setup(CounterAuthorityV1& a,const test::MemoryFixture& f) {
  a.scope=scope;
  a.account={"sim","account","unit","exchange","contract","cash","USD","futures",20241128};
  a.strategy=f.strategy;
  a.reference=f.reference;
  a.login={21,52,20241128,"sim","100000000129"};
  a.parent_orders=a.unsettled_adjustments=a.missing_originals=0;
  a.cut=204;
  a.config_version=5;
  a.query_requests={11,12,13,14};
  a.final_cut=a.exclusive=true;
  a.order_count=2;
  a.max_lots=8;
  a.required_settlement={20241127,17,0};
  a.opening={a.account,{20241127,17,0},132,true,true};
  a.margin_per_lot=10;
  a.fee_per_lot=1;
}

// The issuer sends its own coverage, even when the one denial is unchanged.
std::optional<CounterAuthorityV1::CancelRejectionBatch> read_denials() {
  std::string tag;
  assert(std::cin>>tag);
  if (tag=="NONE") return {};
  CounterAuthorityV1::CancelRejectionBatch batch;
  auto& k=batch.account;
  CounterCancelRejectionV1 rejection;
  Word id{};
  assert(tag=="DENIAL" && std::cin>>k.broker>>k.investor>>k.unit>>k.exchange>>k.instrument
         >>k.cash_account>>k.currency>>k.business>>k.trading_day>>batch.cut>>batch.complete
         >>id>>rejection.client.front>>rejection.client.session>>rejection.client.order_ref
         >>rejection.order_sys_id);
  batch.by_request.emplace(id,rejection);
  return batch;
}

bool authority(CounterAuthorityV1& a,const test::MemoryFixture& f,bool successor) {
  setup(a,f);
  if (successor) {
    // The single final receiver provides explicit enumeration guarantees.
    // No submit list survives at the relay. No attempted cancels crossed
    // the old channel in this fixture.
    std::string proof;
    // A late heartbeat (or its unread suffix) can still be in this pipe.
    // Reject the session at the first unexpected token, without resyncing.
    if (!(std::cin>>proof) || proof!="FROZEN") return false;
    auto& e=a.enumerated.emplace(CounterEnumerationV1{range,3,7,a.cut,11,12,false,false,false,{}});
    assert(std::cin>>a.retired_epoch>>a.exclusive_epoch>>a.last_quote>>a.quote_barrier
                   >>a.receiver_barrier_ns>>e.cut>>a.order_count>>a.trade_count>>e.all_submissions>>e.all_trades
                   >>e.prior_requests_final && a.order_count==2 && a.trade_count<=2);
    a.old_sender_isolated=true;
    a.request_count=a.order_count;
    return true;
  }
  expect("AUTH");
  Word issued{},attempt{};
  assert(std::cin>>a.old_sender_isolated>>a.retired_epoch>>a.exclusive_epoch
                 >>a.last_quote>>a.quote_barrier>>a.receiver_barrier_ns>>issued && issued<=2);
  auto& map=a.numbered.emplace();
  map.range=range;
  auto& refs=map.sources.emplace_back(CounterIssuedReferencesV1::Source{3,7,{}}).references;
  for (Word i=0;i<issued;++i) assert(std::cin>>refs.emplace_back());
  assert(std::cin>>attempt>>a.trade_count && a.trade_count<=3);
  a.request_count=a.order_count+bool(attempt);
  if (attempt) map.cancels.emplace(refs.at(0),attempt);
  a.final_cancel_rejections=read_denials();
  return true;
}

CounterSnapshotV1 query(const CounterAuthorityV1& a) {
  CounterSnapshotV1 q;
  q.account=a.account;
  q.login=a.login;
  expect("CUT");
  Word id=11;
  for (auto& end:q.ends) {
    end.request_id=id++;
    end.complete=true;
    assert(std::cin>>end.cut);
  }
  for (Word i=0;i<a.order_count;++i) {
    expect("ORDER");
    auto& row=q.orders.emplace_back();
    row.client={3,7,{}};
    row.side=buy;
    row.confirmed=row.day_limit_open_speculative=true;
    std::string state;
    assert(std::cin>>row.client.order_ref>>row.order_sys_id>>row.lots>>row.limit_ticks
                   >>row.filled>>row.working>>state);
    assert(state=="working" || state=="filled" || state=="cancelled");
    row.status=state=="working"?State::Working:state=="filled"?State::Filled:State::Cancelled;
  }
  expect("TRADES");
  Word count{};
  assert(std::cin>>count && count<=7);  // Four unit fills, two trades on the next order and a replay.
  for (Word i=0;i<count;++i) {
    auto& t=q.trades.emplace_back();
    t.side=buy;
    t.regular_open_speculative=true;
    assert(std::cin>>t.order_sys_id>>t.order_ref>>t.trade_id>>t.lots>>t.price_ticks);
  }
  expect("POSITION");
  auto& p=q.position.emplace();
  assert(std::cin>>p.long_today>>p.used_margin>>p.frozen_margin);
  expect("FUNDS");
  auto& funds=q.funds.emplace();
  assert(std::cin>>funds.balance>>funds.available>>funds.current_margin>>funds.frozen_margin
                 >>funds.frozen_commission>>funds.commission);
  return q;
}

std::string read_binding(std::string_view tag) {
  expect(tag);
  std::string receipt;
  std::string bytes;
  assert(std::cin>>receipt);
  if (receipt!="-") {
    assert(receipt.size()%2==0);
    for (std::size_t i=0;i<receipt.size();i+=2) {
      unsigned value{};
      const auto end=receipt.data()+i+2;
      const auto read=std::from_chars(end-2,end,value,16);
      assert(read.ec==std::errc{} && read.ptr==end);
      bytes.push_back(static_cast<char>(value));
    }
  }
  return bytes;
}

void read_parent_evidence(CounterAuthorityV1& a) {
  a.issued_parent_binding=read_binding("PLAN");
  expect("PARENTS");
  int installed{};
  Word parents{},ref{},cancel{},evidence{};
  assert(std::cin>>installed>>parents>>ref>>cancel>>evidence && evidence<=4);
  a.parent_orders=parents;
  if (installed) a.parent_allocation=allocation(installed);
  if (cancel) {
    assert(a.enumerated && ref);
    a.enumerated->cancels.emplace(ref,cancel);
  }
  // Only indivisible fills need an independent allocation. Receive them
  // from the issuer before reading the query that must match them.
  if (evidence) {
    auto& batch=a.parent_fills.emplace();
    batch.parent_binding=read_binding("SPLIT_PLAN");
    expect("SPLIT_CUT");
    assert(std::cin>>batch.cut);
  }
  for (Word i=0;i<evidence;++i) {
    expect("SPLIT");
    auto trade=std::make_shared<CounterTradeV1>();
    trade->side=buy;
    trade->regular_open_speculative=true;
    Word parent{},lots{};
    assert(std::cin>>trade->order_sys_id>>trade->order_ref>>trade->trade_id
                   >>trade->lots>>trade->price_ticks>>parent>>lots);
    a.parent_fills->fills.push_back({std::move(trade),{{parent,lots}}});
  }
}

void emit_allocation(const test::MemoryFixture& f,CounterRecoveryV1& claim,
                     const CounterSnapshotV1& q,InMemoryExecutionV1& owner) {
  const auto pending=owner.pending();
  auto other=q.account;
  other.investor+="x";
  const auto emit=[](std::span<const Allocation::Share> shares) {
    assert(!shares.empty());
    for (const auto& share:shares) std::cout<<' '<<share.parent_id<<' '<<share.lots;
    std::cout<<'\n';
  };
  std::cout<<"QUERY_ONLY "<<owner.position_lots().value()<<' '<<owner.reserved_lots().value()<<'\n';
  for (const auto& o:q.orders) {
    assert(!claim.strategy_for_order(q.account,o.client,o.order_sys_id));
    assert(claim.allocations_for_order(q.account,o.client,o.order_sys_id+"x").empty());
    std::cout<<"ORDER "<<o.client.order_ref<<' '<<o.order_sys_id;
    emit(claim.allocations_for_order(q.account,o.client,o.order_sys_id));
  }
  Fact latest{};
  for (const auto& t:q.trades) {
    const auto known=claim.known_fill(q.account,t);
    assert(known);
    if (known->source_sequence>latest.source_sequence) latest=*known;
    auto changed=t;
    ++changed.price_ticks;
    assert(!claim.strategy_for_trade(q.account,t));
    assert(claim.allocations_for_trade(q.account,changed).empty());
    const auto shares=claim.allocations_for_trade(q.account,t);
    assert(claim.replay_fill(owner,q.account,t)==Status::Replay);
    assert(std::ranges::equal(shares,claim.allocations_for_trade(q.account,t)));
    std::cout<<"TRADE "<<t.trade_id<<' '<<t.order_ref<<' '<<t.order_sys_id;
    emit(shares);
  }
  for (Word id:{7001,7002}) {
    const auto* state=claim.parent_state(q.account,id);
    assert(state && !claim.parent_state(other,id));
    const auto& p=state->parent;
    std::cout<<"PARENT "<<p.parent_id<<' '<<p.owner.strategy<<' '<<p.owner.instance<<' '
             <<p.owner.revision<<' '<<p.target_lots<<' '<<state->filled<<' '<<state->working
             <<' '<<state->remaining<<'\n';
  }
  Fact out{};
  assert(owner.try_route(f.quote(5),109,out)==Status::Unavailable && out==Fact{});
  assert(owner.try_route(f.quote(5),109,out,{0,strategies[0]})==Status::Unavailable && out==Fact{});
  assert(owner.try_cancel(87,92,out)==Status::Unavailable && out==Fact{});
  // Simulate one more fill on the still-working second child. It belongs
  // to a later cut and must not change this read-only parent projection.
  assert(latest.plan.plan_id==87);
  ++latest.source_sequence;
  latest.execution_id=9999;
  latest.event_id=8004;
  const auto position=owner.position_lots();
  const auto reserved=owner.reserved_lots();
  assert(owner.try_report(scope,latest)==Status::ReconcileRequired);
  assert(owner.position_lots()==position && owner.reserved_lots()==reserved);
  assert(!claim.receiver_permit() && !claim.parent_state(q.account,7003) && owner.pending()==pending);
  std::cout.flush();
}

void strategy_restore(const CounterReferenceRangeV1& numbers) {
  test::MemoryFixture f;
  CounterAuthorityV1 a;
  setup(a,f);
  a.issued_strategy_binding=read_binding("DIR");
  expect("COVERAGE");
  int installed{};
  bool enumerated{},submits{},trades{},final{};
  assert(std::cin>>installed>>enumerated>>submits>>trades>>final>>a.old_sender_isolated
                 >>a.retired_epoch>>a.exclusive_epoch>>a.last_quote>>a.quote_barrier
                 >>a.request_count>>a.order_count>>a.trade_count>>a.login.maximum_ref);
  assert(a.order_count==2 && a.requests.empty() && !a.numbered);
  if (installed) a.strategy_directory=directory(f,numbers,installed);
  if (enumerated)
    a.enumerated.emplace(CounterEnumerationV1{numbers,3,7,204,11,12,submits,trades,final,{}});
  if (numbers.pooled) read_parent_evidence(a);
  const auto q=query(a);
  auto owner=session(f);
  CounterRecoveryV1 claim(a);
  const auto result=claim.restore(owner,q);
  assert(!claim.receiver_permit() && !owner.delivered());
  if (result!=Result::Ready) {
    assert((result==Result::Incomplete || result==Result::StateMismatch) && !owner.healthy());
    assert(!claim.account_cut(q.account));
    assert(!claim.parent_state(q.account,7001) && !claim.parent_state(q.account,7002));
    for (const auto& o:q.orders) {
      assert(!claim.strategy_for_order(q.account,o.client,o.order_sys_id));
      assert(claim.allocations_for_order(q.account,o.client,o.order_sys_id).empty());
    }
    for (const auto& t:q.trades) {
      assert(!claim.strategy_for_trade(q.account,t));
      assert(claim.allocations_for_trade(q.account,t).empty());
    }
    std::cout<<"BLOCKED "<<(result==Result::Incomplete?"INCOMPLETE":"MISMATCH")<<std::endl;
    return;
  }
  const auto* verified=claim.account_cut(q.account);
  assert(verified && verified->cut==a.cut && verified->funds.available==q.funds->available &&
         verified->position.used_margin==q.position->used_margin &&
         verified->funds.frozen_margin==q.position->frozen_margin);
  if (numbers.pooled) return emit_allocation(f,claim,q,owner);
  const auto emit=[](const CounterStrategyInstanceV1& s) {
    std::cout<<' '<<s.strategy<<' '<<s.instance<<' '<<s.revision<<'\n';
  };
  std::cout<<"QUERY_ONLY "<<owner.position_lots().value()<<' '<<owner.reserved_lots().value()<<'\n';
  const auto pending=owner.pending();
  for (const auto& o:q.orders) {
    const auto entry=claim.strategy_for_order(q.account,o.client,o.order_sys_id);
    assert(entry && !claim.strategy_for_order(q.account,o.client,o.order_sys_id+"x"));
    std::cout<<"ORDER "<<o.client.order_ref<<' '<<o.order_sys_id;
    emit(*entry);
  }
  for (const auto& t:q.trades) {
    const auto entry=claim.strategy_for_trade(q.account,t);
    auto other=t;
    other.order_sys_id+="x";
    assert(entry && !claim.strategy_for_trade(q.account,other));
    assert(claim.replay_fill(owner,q.account,t)==Status::Replay);
    assert(claim.strategy_for_trade(q.account,t)==entry);
    std::cout<<"TRADE "<<t.trade_id<<' '<<t.order_ref<<' '<<t.order_sys_id;
    emit(*entry);
  }
  assert(!claim.receiver_permit() && owner.pending()==pending);
  std::cout.flush();
}

// Query the surviving venue again after the successor retires. Retain
// the same coverage contract through reopening, without a fallback.
std::optional<Word> verify_reopen(MemorySidecarV1& log,const CounterAuthorityV1& prior,
                                  const Fact& request,Word delivered,Word protected_ref,Word cancel_id) {
  test::MemoryFixture f;
  std::optional<CounterEnumerationV1> coverage;
  if (prior.enumerated) {
    // Never advance an old certificate by changing its cut locally.
    expect("SEALED");
    auto& e=coverage.emplace(CounterEnumerationV1{range,3,7,0,11,12,false,false,false,{}});
    Word retired{},orders{},trades{};
    assert(std::cin>>retired>>e.cut>>orders>>trades>>e.all_submissions>>e.all_trades
                   >>e.prior_requests_final && retired==prior.exclusive_epoch
                   && orders==prior.order_count+1 && trades==prior.trade_count+1);
    if (cancel_id) e.cancels.emplace(protected_ref,cancel_id);
  }
  const auto denials=prior.final_cancel_rejections ? read_denials() : std::nullopt;
  const auto configure=[&](CounterAuthorityV1& a) {
    setup(a,f);
    a.trade_id_rule=prior.trade_id_rule;
    const auto ref=range.reference(request).value();
    a.cut=205;
    a.retired_epoch=prior.exclusive_epoch;
    a.exclusive_epoch=a.retired_epoch+1;
    a.old_sender_isolated=true;
    a.login={22,53,20241128,"sim",std::to_string(ref)};
    a.order_count=prior.order_count+1;
    a.request_count=prior.request_count+1+bool(cancel_id);
    a.trade_count=prior.trade_count+1;
    if (coverage) {
      a.enumerated=coverage;
    } else {
      a.numbered=prior.numbered;
      a.numbered->sources.front().references.push_back(ref);
    }
    a.final_cancel_rejections=denials;
    a.last_quote=request.quote_sequence;
    a.quote_barrier=f.quote(a.last_quote).receive_time_ns;
    a.minimum_local_delivery=delivered;
  };
  CounterAuthorityV1 proof;
  configure(proof);
  const auto latest=query(proof);
  if (coverage) {
    // The local normalized prefix does not store exchange order IDs.
    // Require the surviving broker to check the complete second response.
    std::cout<<"READBACK "<<live_test::response(latest)<<std::endl;
    std::string verdict;
    assert(std::cin>>verdict && (verdict=="MATCH" || verdict=="DIFFERENT"));
    if (verdict!="MATCH") return {};
  }
  auto replacement=session(f);
  CounterRecoveryV1 recovery(proof);
  const auto result=recovery.restore(replacement,latest,&log);
  assert(!recovery.receiver_permit());
  if (result!=Result::Ready) {
    assert(result==Result::Incomplete && prior.final_cancel_rejections &&
           !replacement.healthy() && !recovery.account_cut(latest.account));
    return {};
  }
  // Same prices, lots and balances, but a different trade identifier.
  // Never match a prefix on the economics alone.
  auto changed=latest;
  assert(!changed.trades.empty() &&
         changed.trades.front().order_ref==proof.login.maximum_ref);
  changed.trades.front().trade_id=prior.trade_id_rule==CounterTradeIdRuleV1::Decimal9To16
      ? "9999999999999998" : "X1";
  CounterAuthorityV1 wrong;
  configure(wrong);
  auto reject=session(f);
  CounterRecoveryV1 bad(wrong);
  assert(bad.restore(reject,changed,&log)==Result::PrefixConflict);
  assert(!bad.receiver_permit() && !reject.healthy());

  for (const auto& t:latest.trades)
    assert(recovery.replay_fill(replacement,latest.account,t)==Status::Replay);
  assert(replacement.position_lots()==static_cast<std::int64_t>(latest.position->long_today));
  assert(replacement.reserved_lots()==latest.position->frozen_margin/proof.margin_per_lot);
  assert(replacement.delivered()==delivered && !replacement.pending());
  std::cout<<"VERIFIED "<<latest.trades.front().trade_id<<' '<<delivered<<std::endl;
  return replacement.reserved_lots();
}

void verify_storage(MemorySidecarV1& log,const SimulatedCounterV1& gateway,Word delivered) {
  const auto stored=log.facts();
  assert(log.healthy() && stored.size()==gateway.facts().size() && stored.size()==delivered);
  Word index=0;
  for (auto fact:gateway.facts()) {
    fact.delivery_sequence=++index;
    assert(stored[index-1]==fact);
  }
}

void restore(std::string_view mode,bool decimal=false,const std::filesystem::path& prefix={},
             std::span<const Fact> archive={},bool fresh_disk=false) {
  test::MemoryFixture f;
  CounterAuthorityV1 a;
  if (!authority(a,f,mode=="successor")) {
    std::cout<<"BLOCKED NO_PROOF"<<std::endl;
    return;
  }
  if (decimal) a.trade_id_rule=CounterTradeIdRuleV1::Decimal9To16;
  const auto q=query(a);
  auto owner=session(f);
  SimulatedCounterV1 gateway(scope,8,64,512);
  CounterSendFenceV1 sender(scope,42,CounterSendFenceV1::OriginalIssuer{});
  const bool host=!prefix.empty();
  std::optional<MemorySidecarV1> evidence;
  if (host) {
    if (archive.empty()) {
      // Explicitly no prior receipt. Never infer this from a damaged file.
      assert(fresh_disk && !std::filesystem::exists(prefix));
    } else {
      a.confirmed_delivery.emplace(CounterAuthorityV1::DeliveryArchive{
          scope,a.account,a.retired_epoch,1,archive});
    }
    if (!fresh_disk) {
      a.minimum_local_delivery=1;
      evidence.emplace(prefix,scope,MemorySidecarOpenModeV1::RecoverExisting);
    }
  }
  CounterRecoveryV1 claim(a,sender);
  const auto result=claim.restore(owner,q,evidence?&*evidence:nullptr,&gateway);
  evidence.reset();
  const auto permit=claim.receiver_permit();
  Fact request{},fill{};
  if (result!=Result::Ready) {
    assert(result==Result::Incomplete || result==Result::StateMismatch ||
           (host && result==Result::PrefixConflict));
    assert(!permit && !owner.healthy() && !owner.pending() && gateway.facts().empty());
    assert(owner.try_route(f.quote(5),109,request)==Status::Faulted && request==Fact{});
    std::cout<<"BLOCKED "<<(result==Result::Incomplete?"INCOMPLETE":
                            result==Result::PrefixConflict?"PREFIX":"MISMATCH")<<std::endl;
    return;
  }
  const Word local=host && !fresh_disk;
  assert(permit && owner.delivered()==local);
  if (host) assert(owner.pending()==4-local && !owner.queued() && gateway.facts().size()==4);
  for (const auto& t:q.trades) assert(claim.replay_fill(owner,q.account,t)==Status::Replay);
  // The last observation did not generate an order. Neither its sequence
  // nor its timestamp can be inferred from the last order at the venue.
  const Word next=a.last_quote+1;
  assert(next==(mode=="successor"?6U:5U));
  auto old_sequence=f.quote(next);
  old_sequence.sequence=a.last_quote;
  auto old_receive=f.quote(next);
  old_receive.receive_time_ns=a.quote_barrier;
  assert(owner.try_route(old_sequence,109,request)==Status::Unavailable && request==Fact{});
  assert(owner.try_route(old_receive,109,request)==Status::Unavailable && request==Fact{});
  if (mode=="delayed") {
    auto stale=f.quote(5);
    stale.exchange_time_ns=103;
    const auto pending=owner.pending();
    assert(owner.try_route(stale,109,request)==Status::ReconcileRequired && request==Fact{});
    assert(owner.try_route(f.quote(5),109,request)==Status::ReconcileRequired && request==Fact{});
    std::thread receiver([&] {
      Fact item{};
      assert(gateway.bind_receiver(permit) && gateway.try_receive(109,item)==Receive::Empty);
    });
    receiver.join();
    assert(owner.pending()==pending && owner.retire_gateway());
    std::cout<<"ISOLATED OLD_BOOK"<<std::endl;
    return;
  }
  const auto position=owner.position_lots().value();
  const auto held=owner.reserved_lots().value();
  // Finish the control exchange before starting the new quote stream.
  // Never queue a decision while waiting for an external receiver grant.
  if (mode=="successor") {
    std::cout<<"READY "<<position<<' '<<held<<' '<<a.retired_epoch<<' '<<a.exclusive_epoch
             <<' '<<a.last_quote<<' '<<a.quote_barrier<<' '<<a.receiver_barrier_ns<<' '
             <<live_test::response(q)<<std::endl;
    std::string action;
    assert(std::cin>>action);
    if (action=="REQUERY" || action=="UNKNOWN") {
      const auto pending=owner.pending();
      assert(owner.retire_gateway());
      assert(owner.try_route(f.quote(next),109,request)==Status::Unavailable && request==Fact{});
      assert(owner.pending()==pending && owner.delivered()==local);
      std::cout<<"ISOLATED "<<(action=="REQUERY"?"CUT_CHANGED":"NO_GRANT")<<std::endl;
      return;
    }
    assert(action=="ACTIVE");
  }
  assert(owner.try_route(f.quote(next),104+next,request)==Status::HandedOff);
  assert(request.plan.order_id==901+next && request.quote_sequence==next);
  std::binary_semaphore filled{0},protect{0},finished{0};
  Fact cancel{},cancelled{};
  Word protected_ref{};
  std::thread venue([&] {
    assert(gateway.bind_receiver(permit));
    Fact item{},extra{};
    MemoryDispatchTimeV1 timing{};
    const Word first_hop=104+next;
    assert(gateway.try_receive(first_hop,item,nullptr,&timing)==Receive::Accepted && item==request &&
           gateway.try_receive(first_hop,extra)==Receive::Empty);
    if (mode=="successor") publish_command(item,range.reference(item).value(),timing,first_hop);
    else {
      std::cout<<"READY "<<position<<' '<<held<<'\n';
      publish(item);
    }
    std::cout.flush();
    expect("FILL");
    Word ref{},lots{},seq=1;
    std::int64_t price{};
    std::string trade;
    assert(std::cin>>ref>>lots>>price>>trade && ref==range.reference(item) && lots==item.lots);
    Word execution{};
    if (decimal) {
      execution=counter_decimal_trade_id_v1(trade);
      assert(execution && a.extended_trade_ids.empty());
    } else {
      assert(trade.size()==2 && trade=="T"+std::to_string(q.trades.size()+1));
      execution=(Word(trade[0])<<8)|Word(trade[1]);
    }
    if (mode=="successor") assert(ref==100000000325ULL && lots==4 && price==99);
    for (const auto& fact:gateway.facts()) seq=std::max(seq,fact.source_sequence);
    fill={0,Kind::Fill,item.plan,item.quote_sequence,seq+1,1004,execution,0,lots,price};
    assert(gateway.record(scope,fill));
    filled.release();
    if (host) {
      protect.acquire();
      constexpr Word cancel_hop=120;
      assert(gateway.try_receive(cancel_hop,item,nullptr,&timing)==Receive::Accepted && item==cancel &&
             gateway.try_receive(cancel_hop,extra)==Receive::Empty);
      const auto& original=gateway.orders()[1].submit;
      assert(item.plan==original.plan && item.cancel_request_id==92);
      protected_ref=range.reference(original).value();
      publish_command(item,protected_ref,timing,cancel_hop);
      std::cout.flush();
      expect("CANCELLED");
      Word id{};
      assert(std::cin>>id>>lots && id==item.cancel_request_id && lots==item.plan.lots);
      cancelled={0,Kind::Cancelled,item.plan,item.quote_sequence,fill.source_sequence+1,
                 1005,0,id,lots};
      assert(gateway.record(scope,cancelled));
    }
  });
  filled.acquire();
  assert(owner.try_report(scope,fill)==Status::ReportApplied);
  assert(owner.try_report(scope,fill)==Status::Replay);
  assert(owner.position_lots()==position+4 && owner.reserved_lots()==held &&
         owner.delivered()==local);
  if (!host) {
    venue.join();
    assert(owner.retire_gateway());
  }
  char dir[]="/tmp/gtrader-cold-XXXXXX";
  if (!host) assert(::mkdtemp(dir));
  const auto file=host?prefix:std::filesystem::path(dir)/"facts";
  std::atomic<bool> confirmed{};
  std::thread storage([&] {
    using Mode=MemorySidecarOpenModeV1;
    MemorySidecarV1 log(file,scope,local?Mode::RecoverExisting:Mode::CreateNew);
    const auto store=[&] {
      while (owner.pending())
        assert(log.consume_batch(owner,MemorySidecarV1::max_batch)==MemorySidecarStepV1::Stored);
    };
    store();
    if (!host) return;
    verify_storage(log,gateway,owner.delivered());
    // The supervisor can issue PROTECT as soon as the receipt is visible.
    // Keep the writer off the receiver's iostream, including its flush state.
    std::ostringstream receipt;
    receipt<<"DURABLE "<<a.exclusive_epoch<<' '<<request.plan.order_id<<' '
           <<static_cast<char>(fill.execution_id>>8)<<static_cast<char>(fill.execution_id&255)
           <<' '<<owner.delivered()<<'\n';
    const auto bytes=receipt.str();
    confirmed.store(true);
    assert(::write(STDOUT_FILENO,bytes.data(),bytes.size())==static_cast<ssize_t>(bytes.size()));
    finished.acquire();
    store();
  });
  if (host) {
    // Only the supervisor sequences test inputs. The same original
    // receiver thread must still service a newly issued protective cancel.
    expect("PROTECT");
    assert(confirmed.load() && owner.healthy() && owner.delivered()==6 && !owner.pending());
    assert(owner.try_cancel(87,92,cancel)==Status::CancelRequested);
    protect.release();
    venue.join();
    assert(owner.try_report(scope,cancelled)==Status::ReportApplied);
    assert(owner.try_report(scope,cancelled)==Status::Replay);
    // The venue has no working lots, but the sender still protects every
    // possible late fill until the independent closing cut is reconciled.
    assert(owner.reserved_lots()==4 && owner.protected_slots()==4);
    assert(owner.delivered()==6 && owner.pending()==2);
    finished.release();
  }
  storage.join();
  if (host) {
    assert(owner.delivered()==8 && !owner.pending());
    std::cout<<"PROTECTED "<<cancel.cancel_request_id<<' '<<owner.reserved_lots().value()
             <<' '<<owner.delivered()<<std::endl;
    expect("RETIRE");
    assert(owner.retire_gateway());
  }
  std::optional<Word> reconciled_hold;
  {
    MemorySidecarV1 reopened(file,scope,MemorySidecarOpenModeV1::RecoverExisting);
    verify_storage(reopened,gateway,owner.delivered());
    reconciled_hold=verify_reopen(reopened,a,request,owner.delivered(),protected_ref,cancel.cancel_request_id);
  }
  if (!host) std::filesystem::remove_all(dir);
  if (!reconciled_hold) {
    std::cout<<"ISOLATED READBACK"<<std::endl;
    return;
  }
  std::cout<<"ACK "<<owner.position_lots().value()<<' '<<*reconciled_hold
           <<' '<<owner.delivered()<<std::endl;
}

// Only the standby's clock and the actual challenge responses are visible.
// A partial reply must not turn a bounded observation into a blocking read.
void monitor_sender() {
  using Clock=std::chrono::steady_clock;
  using namespace std::chrono;
  for (Word token=1;;++token) {
    const auto start=Clock::now();
    const auto deadline=start+milliseconds(300);
    std::cout<<"PING "<<token<<std::endl;
    const auto expected="PONG "+std::to_string(token)+"\n";
    for (const char c:expected) {
      const auto wait=ceil<milliseconds>(deadline-Clock::now()).count();
      pollfd pending{STDIN_FILENO,POLLIN,0};
      if (wait<=0 || ::poll(&pending,1,static_cast<int>(wait))==0) {
        const auto elapsed=duration_cast<milliseconds>(Clock::now()-start);
        assert(elapsed.count()>=300);
        std::cout<<"SUSPECT "<<elapsed.count()<<std::endl;
        return;
      }
      char answer{};
      assert((pending.revents&POLLIN) && ::read(STDIN_FILENO,&answer,1)==1 && answer==c);
    }
  }
}

// A separate host owns its own journal. Only one acknowledged original
// crosses this boundary before failure. No per-order issuer list is used.
void standby(std::string_view mode) {
  using Mode=MemorySidecarOpenModeV1;
  char dir[]="/tmp/gtrader-standby-XXXXXX";
  assert(::mkdtemp(dir));
  const auto file=std::filesystem::path(dir)/"facts";
  Fact confirmed{};
  if (mode=="zero_prefix") {
    // No old delivery or command is exported to this standby. Only the
    // independent receiver and issuer may establish the takeover cut.
    std::cout<<"UNWRITTEN"<<std::endl;
  } else {
    std::string line;
    assert(std::getline(std::cin,line));
    confirmed=live_test::parse_command(line,range);
    assert(confirmed.kind==Kind::Submit);
    const auto original=range.reference(confirmed).value();
    confirmed.delivery_sequence=1;
    {
      MemorySidecarV1 writer(file,scope,Mode::CreateNew);
      assert(writer.append(confirmed));
    }
    MemorySidecarV1 reopened(file,scope,Mode::RecoverExisting);
    assert(reopened.healthy() && reopened.facts().size()==1 && reopened.facts()[0]==confirmed);
    std::cout<<"SYNCED "<<confirmed.delivery_sequence<<' '<<original<<std::endl;
  }
  // No authority while the coordinator is still attaching the old sender
  // and staging in-flight traffic. The process watchdog bounds this barrier.
  std::string arm;
  if (!std::getline(std::cin,arm) || arm!="ARM") {
    std::filesystem::remove_all(dir);
    std::cout<<"BLOCKED UNARMED"<<std::endl;
    return;
  }
  monitor_sender();
  // The independent receipt outlives both old endpoints. An explicitly
  // fresh journal has no local credit. Never retry an invalid file as fresh.
  if (mode=="zero_prefix") {
    restore("successor",false,file,{},true);
  } else if (mode=="fresh_disk") {
    restore("successor",false,std::filesystem::path(dir)/"new",{&confirmed,1},true);
  } else if (mode=="rollback") {
    const auto empty=std::filesystem::path(dir)/"empty";
    {
      MemorySidecarV1 prior(empty,scope,Mode::CreateNew);
      assert(prior.healthy() && prior.facts().empty());
    }
    restore("successor",false,empty,{&confirmed,1});
  } else {
    if (mode=="corrupt") {
      std::fstream bytes(file,std::ios::binary|std::ios::in|std::ios::out);
      bytes.seekg(-1,std::ios::end);
      const int last=bytes.get();
      assert(last!=EOF);
      bytes.seekp(-1,std::ios::end);
      bytes.put(static_cast<char>(last^1));
      bytes.close();
      assert(bytes);
    }
    restore("successor",false,file,{&confirmed,1});
  }
  std::filesystem::remove_all(dir);
}
} // namespace

int main(int argc,char** argv) {
  ::alarm(30);
  assert(argc==2);
  const std::string_view mode=argv[1];
  if (mode=="live") live();
  else if (mode=="standby" || mode=="rollback" || mode=="corrupt" || mode=="fresh_disk" || mode=="zero_prefix") standby(mode);
  else if (mode=="strategy_restore") strategy_restore(strategy_range);
  else if (mode=="allocation_restore") strategy_restore(pooled_range);
  else if (mode=="dense_allocation_restore") strategy_restore(dense_pooled_range);
  else if (mode=="restore" || mode=="delayed" || mode=="successor") restore(mode);
  else if (mode=="restore_decimal" || mode=="delayed_decimal")
    restore(mode.substr(0,mode.find('_')),true);
  else {
    assert(mode=="submit" || mode=="cancel" || mode=="gap" || mode=="abrupt" || mode=="strategy_source" ||
           mode=="allocation_source" || mode=="dense_allocation_source");
    supervise(mode);
  }
}

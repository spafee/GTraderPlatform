#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/continuous_counter_v1.hpp>
#include "ibkr_protocol_fixture_v1.hpp"
#include "cqg_protocol_fixture_v1.hpp"
#include <cstdlib>
#include <cassert>
#include <string>
using namespace gtrader::execution_projection;
using namespace gtrader::execution_projection::counter;
using Step=BusinessStepV1;
template<class F> auto start(std::filesystem::path root,U account,Ticket& t){
  auto b=F::binding();
  b.scope.account_id=b.reference.book.account_id=account;
  b.scope.venue_session_id=200+account;
  b.scope.producer_id=400+account;
  b.scope.book_id=b.reference.book.book_id=300+account;
  auto strategy=gtrader::test::MemoryFixture{}.strategy;
  strategy.account=account; strategy.book=b.scope.book_id;
  BusinessGroupConfigV1 a{{1,99+account,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
  BusinessPartitionV1 p{b.scope,strategy,b.reference,902,1,802,602,8,91,43,1,{}};
  p.order_capacity=p.strategy.max_sequence=2;
  a.partitions.push_back(p); a.active_slots=2;
  MemoryBusinessGroupV1::Replay::Funding terms{a.group,account,p.reference.currency,90000,100,2};
  auto g=ContinuousCounterV1<typename F::Protocol>::start(b,a,{a.group,20241128,1,90},{4,1ULL<<30,18,100},terms,root,4);
  assert(g && g->connect(11) && g->login(11,F::login()));
  Request r{Query::Instrument,11,1};
  auto inst=F::instrument();
  assert(g->query(r) && g->page({r,true,0},&inst));
  assert(g->activate({b.scope,7,11,account*1000,true}) && g->subscribe());
  assert(g->depth({11,1,103,104},F::depth(),105,105,t)==Step::Reserved);
  return g;
}
struct Counter:IReportSink {
  U fills{};
  bool apply(const Report& r) override {
    if(r.fact.kind==MemoryRouteKindV1::Fill) ++fills;
    return true;
  }
};
void capacity() {
  Counter sink;
  auto b=CqgFixture::binding();
  OfflineGatewayV1<CqgProtocol> g(b,sink,2,4,35);
  assert(g.connect(11) && g.login(11,CqgFixture::login()) && g.activate({b.scope,7,11,701,true}));
  auto s=CqgFixture::command();
  s.ticket=g.identify(s.ticket.order);
  s.command.lots=s.command.plan.lots=35;
  auto ord=CqgFixture::order("000001","1001",State::Working,0);
  ord.qty.significand=35;
  assert(g.submit(s) && g.order(11,ord)==Outcome::Applied);
  assert(!g.fill_room());
  auto extra=s;
  extra.ticket=g.identify(++extra.command.plan.order_id);
  ++extra.command.plan.reservation_id;
  ++extra.command.plan.plan_id;
  extra.reference=Id("000002");
  assert(!g.submit(extra) && g.stage()==Stage::Ready);
  for(int i=1;i<=35;i++){
    auto row=CqgFixture::trade("000001","1001",std::to_string(i),1);
    assert(g.trade(11,row)==Outcome::Applied);
    assert(g.trade(11,row)==Outcome::Duplicate);
    assert(sink.fills==U(i));
  }
}
void identities(const std::filesystem::path& dir) {
  Ticket ta{},tb{};
  auto a=start<IbkrFixture>(dir/"A",10,ta);
  auto z=start<CqgFixture>(dir/"B",11,tb);
  assert(ta.segment==tb.segment && ta.order==tb.order && ta!=tb);
  assert(z->submit(ta,Id("000002"),106)==Step::Refused);
  assert(z->submit(tb,Id("C-000002"),106)==Step::Refused);
  assert(z->submit(tb,Id("000002"),106)==Step::Submitted);
  assert(z->order(11,CqgFixture::order("000002","1002",State::Working,0),107)==Outcome::Applied);
  assert(z->cancel(ta,801,108)==Step::Refused);
  assert(!CqgFixture::contains(z->protocol(),"C-000002"));
  assert(z->cancel(tb,801,108)==Step::CancelRequested);
  assert(CqgFixture::contains(z->protocol(),"C-000002"));
}
void query_failure(const std::filesystem::path& dir) {
  Ticket t{};
  auto a=start<IbkrFixture>(dir/"A",10,t);
  assert(a->submit(t,Id("000001"),106)==Step::Submitted);
  assert(a->order(11,IbkrFixture::order("000001","1001",State::Working,0),107)==Outcome::Applied);
  Request req{Query::Funds,11,2};
  assert(a->query(req) && !a->end({req,true,1}) && !a->rows(req));
  assert(a->stage()==Stage::Restricted && a->restriction()==Restriction::QueryFailure);
  Ticket blocked{};
  assert(a->depth({11,2,107,108},IbkrFixture::depth(),109,109,blocked)==Step::Refused);
  assert(a->cancel(t,801,110)==Step::CancelRequested);
  auto trade=IbkrFixture::trade("000001","1001","000123",1);
  assert(a->trade(11,trade,111)==Outcome::Applied);
  assert(a->trade(11,trade,112)==Outcome::Duplicate);
  assert(a->owner().position(10,7,99)==1 && a->owner().exposure(10)->held==3);
}
void pending_cancel(const std::filesystem::path& dir) {
  using F=IbkrFixture;
  Ticket t{};
  auto a=start<F>(dir/"pending",10,t);
  assert(a->submit(t,Id("000001"),106)==Step::Submitted);
  const auto before=a->owner().published(t.segment);
  assert(a->cancel(t,801,106)==Step::Refused && a->owner().published(t.segment)==before);
  // PendingSubmit may already carry an external system ID. The venue
  // still has not acknowledged the submission.
  assert(a->order(11,F::order("000001","1001",State::Pending,0),107)==Outcome::Pending);
  assert(a->cancel(t,801,108)==Step::Refused);
  assert(a->stage()==Stage::Ready && !a->protocol().action.order_id &&
         a->owner().published(t.segment)==before && a->owner().exposure(10)->held==4);
  assert(a->order(11,F::order("000001","1001",State::Working,0),109)==Outcome::Applied);
  assert(a->cancel(t,801,110)==Step::CancelRequested);
  F::check_cancel(a->protocol(),"1001");
  assert(a->cancel(t,801,111)==Step::Replay);
  assert(a->cancel(t,802,111)==Step::Refused);
  assert(a->order(11,F::order("000001","1001",State::Cancelled,1),112)==Outcome::Pending);
  assert(a->cancel(t,801,112)==Step::Replay);
  assert(a->trade(11,F::trade("000001","1001","000123",1),113)==Outcome::Applied);
  assert(a->owner().position(10,7,99)==1 && a->owner().exposure(10)->held==3);
  assert(a->order(11,F::order("000001","1001",State::Cancelled,1),114)==Outcome::Duplicate);
  assert(a->cancel(t,801,115)==Step::Refused);
}
// A new fill after independently certified finality contradicts the
// cut. Do not let either economic projection absorb it on its own.
void after_finality(const std::filesystem::path& dir) {
  using F=IbkrFixture;
  Ticket t{};
  auto a=start<F>(dir/"final",10,t);
  assert(a->submit(t,Id("000001"),106)==Step::Submitted);
  assert(a->order(11,F::order("000001","1001",State::Working,0),107)==Outcome::Applied);
  const auto trade=F::trade("000001","1001","000123",1);
  assert(a->trade(11,trade,108)==Outcome::Applied);
  assert(a->cancel(t,801,109)==Step::CancelRequested);
  assert(a->order(11,F::order("000001","1001",State::Cancelled,1),110)==Outcome::Applied);
  assert(a->confirm(t,{10002,1,4,true,true}));
  const auto through=a->owner().published(t.segment);
  assert(a->trade(11,trade,111)==Outcome::Duplicate);
  assert(a->trade(11,F::trade("000001","1001","000124",1),112)==Outcome::Frozen);
  assert(a->owner().published(t.segment)==through && a->owner().position(10,7,99)==1);
  assert(a->owner().exposure(10)->held==3 && a->owner().exposure(10)->filled==1);
  assert(a->positions().position(Direction::Long).today==1 && a->stage()==Stage::Frozen);
}
void deferred(const std::filesystem::path& dir) {
  Ticket t{};
  auto a=start<IbkrFixture>(dir/"reorder",10,t);
  assert(a->submit(t,Id("000001"),106)==Step::Submitted);
  auto row=IbkrFixture::trade("000001","1001","000123",1);
  assert(a->trade(11,row,107)==Outcome::Pending);
  assert(a->trade(11,row,108)==Outcome::Duplicate);
  assert(a->owner().position(10,7,99)==0 && a->owner().exposure(10)->held==4);
  assert(a->order(11,IbkrFixture::order("000001","1001",State::Working,0),109)==Outcome::Applied);
  assert(a->owner().position(10,7,99)==1 && a->owner().exposure(10)->held==3);
  assert(a->cancel(t,801,110)==Step::CancelRequested);
  assert(a->order(11,IbkrFixture::order("000001","1001",State::Cancelled,2),111)==Outcome::Pending);
  assert(a->owner().position(10,7,99)==1);
  assert(a->trade(11,IbkrFixture::trade("000001","1001","000124",1),112)==Outcome::Applied);
  assert(a->owner().position(10,7,99)==2 && a->owner().exposure(10)->held==2);
  assert(a->trade(11,IbkrFixture::trade("000001","1001","000125",1),113)==Outcome::Applied);
  assert(a->owner().position(10,7,99)==3 && a->owner().exposure(10)->held==1);
  assert(a->restriction()==Restriction::UnmatchedReport);
}
void deferred_cancel(const std::filesystem::path& dir) {
  using F=IbkrFixture;
  for (auto state:{State::Partial,State::Filled,State::Cancelled,State::CancelPending}) {
    Ticket t{};
    auto a=start<F>(dir/std::to_string(U(state)),10,t);
    assert(a->submit(t,Id("000001"),106)==Step::Submitted);
    assert(a->order(11,F::order("000001","1001",State::Working,0),107)==Outcome::Applied);
    auto status=F::order("000001","1001",state,state==State::Filled ? 4 : 1);
    assert(a->order(11,status,108)==Outcome::Pending);
    if (state==State::Partial) {
      assert(a->cancel(t,801,109)==Step::CancelRequested);
      assert(a->trade(11,F::trade("000001","1001","000123",1),110)==Outcome::Applied);
      assert(a->owner().position(10,7,99)==1 && a->owner().exposure(10)->held==3);
      continue;
    }
    // A new cancellation cannot explain a terminal or cancelling notice
    // already received before its individual trades.
    const auto before=a->owner().published(t.segment);
    assert(a->cancel(t,801,109)==Step::Refused && !a->protocol().action.order_id);
    assert(a->owner().published(t.segment)==before && a->owner().exposure(10)->held==4);
  }
}
void error_response(bool submit) {
  Counter sink;
  auto b=CqgFixture::binding();
  OfflineGatewayV1<CqgProtocol> g(b,sink,2,4,8);
  assert(g.connect(11) && g.login(11,CqgFixture::login()) && g.activate({b.scope,7,11,701,true}));
  auto s=CqgFixture::command();
  s.ticket=g.identify(s.ticket.order);
  s.command.event_id=919; // Deliberately different from plan_id and order_id.
  auto c=CqgFixture::cancellation();
  c.ticket=s.ticket;
  assert(g.submit(s) && !g.cancel(c) && g.stage()==Stage::Ready);
  if (!submit) {
    assert(g.order(11,CqgFixture::order("000001","1001",State::Working,0))==Outcome::Applied);
    assert(g.cancel(c));
  }
  const auto& action=submit ? s.command : c.command;
  NativeActionError error{b.vendor,b.scope,11,b.investor,s.reference,action.kind,action.event_id,21,93};
  s={}; // The caller can reuse the entire submission buffer immediately.
  assert(g.action_error(error)==Outcome::Pending && g.restriction()==Restriction::UncertainAction);
  assert(g.action_error(error)==Outcome::Duplicate && g.action_failure(c.ticket,!submit)==error);
  assert(!g.cancel(c));
  if (!submit) {
    assert(g.trade(11,CqgFixture::trade("000001","1001","42",1))==Outcome::Applied);
    assert(sink.fills==1);
  }
  error.request_id++;
  assert(g.action_error(error)==Outcome::Frozen);
}
void corrections(const std::filesystem::path& dir) {
  Ticket t{};
  auto a=start<IbkrFixture>(dir/"correct",10,t);
  assert(a->submit(t,Id("000001"),106)==Step::Submitted);
  assert(a->order(11,IbkrFixture::order("000001","1001",State::Working,0),107)==Outcome::Applied);
  auto fill=IbkrFixture::trade("000001","1001","000123",2);
  assert(a->trade(11,fill,108)==Outcome::Applied);
  const auto& long_side=a->positions().position(Direction::Long);
  assert(long_side.today==2 && long_side.pending_open==2);
  const U first=10001;
  gtrader::execution::ExecutionCorrectionV2 undo{300,1,7,91,43,1,301,first,
    {1,7,210,first},0,1,gtrader::execution::CorrectionKindV2::Reverse,
    {1,91,7,43,300},{1,410,7,42,first},{}};
  assert(a->correct(t,"other",undo,109)==Step::Refused);
  assert(a->correct(t,"000123",undo,109)==Step::Corrected);
  assert(a->correct(t,"000123",undo,109)==Step::Replay);
  assert(!long_side.today && long_side.pending_open==4);
  assert(a->trade(11,fill,110)==Outcome::Duplicate && !long_side.today);
  assert(a->cancel(t,801,110)==Step::CancelRequested);
  assert(a->trade(11,IbkrFixture::trade("000001","1001","000124",4),111)==Outcome::Applied);
  assert(long_side.today==4 && long_side.pending_open==0 && a->owner().position(10,7,99)==4);
}
int main() {
  char tmp[]="/tmp/counter-guard-XXXXXX";
  assert(mkdtemp(tmp));
  const std::filesystem::path root(tmp);
  identities(root/"identity");
  query_failure(root/"query");
  capacity();
  pending_cancel(root);
  after_finality(root);
  deferred(root);
  deferred_cancel(root);
  corrections(root);
  error_response(true);
  error_response(false);
  std::filesystem::remove_all(root);
}

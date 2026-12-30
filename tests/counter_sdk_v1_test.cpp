#include "counter_scenario_v1.hpp"
#ifdef TEST_TAP
#include "tap_mixed_modes_v1.hpp"
#include "tap_trader_modes_v1.hpp"

namespace {
struct RejectFinal final:ICounterEvidenceV1 {
  bool attempted{};
  bool append(const CounterEventV1& e,const CounterViewV1& v,U) noexcept override {
    if (e.action!=CounterActionV1::Final) return true;
    attempted=true;
    assert(e.offset==Offset::Net && !v.longs.pending_open && !v.shorts.frozen_yesterday);
    return false;
  }
};

void trader_choices(const std::filesystem::path& dir) {
  using Trader=TapTraderModeV1;
  using Mode=Trader::Mode;
  using Reason=Trader::Reason;
  using Rule=Risk::CloseRule;
  const auto b=F::binding();
  const auto tenant=b.scope.tenant_id;
  const Id id("Alice");
  auto trader=std::make_shared<Trader>(tenant,id);
  assert(!trader->select(tenant+1,id,Mode::Net));
  assert(!trader->select(tenant,Id("Bob"),Mode::Net));
  assert(!trader->select(tenant,id,Mode(99)) && trader->mode()==Mode::FollowProduct);
  const auto run=[&](Text path,char product,Risk::Initial initial,Mode choice,
                     Offset intent,Offset native,Reason reason=Reason::Allowed) {
    assert(trader->select(tenant,id,choice));
    auto g=start(dir/path,product=='N' ? Offset::Net : Offset::Open,initial,{},trader);
    auto i=F::instrument();
    i.commodity.OpenCloseMode=product;
    assert(query<Instrument>(*g,Query::Instrument,1,i).native_close_mode==product);
    assert(g->activate({b.scope,7,11,701,true,true}) && g->subscribe());
    const auto preview=g->tap_preview(intent);
    assert(preview.reason==reason && preview.native==native);
    Ticket t{};
    const auto step=g->depth({11,1,103,104},F::depth(),105,105,t,intent);
    if (reason!=Reason::Allowed) {
      assert(step==Step::Observed && !t.order && !g->owner().exposure(10)->held);
      return;
    }
    assert(step==Step::Reserved);
    // A change affects future input only. All later turns use the ticket's original effect.
    assert(trader->select(tenant,id,choice==Mode::Net ? Mode::OpenClose : Mode::Net));
    assert(g->submit(t,Id("000001"),106)==Step::Submitted);
    F::check_insert(g->protocol(),native);
    auto work=F::order("000001",sys1,State::Working,0);
    work.PositionEffect=g->protocol().input.PositionEffect;
    assert(g->order(11,work,107)==Outcome::Applied);
    assert(g->amend({t,951,1,4,99,Id("000001")},108)==AmendResult::Requested);
    assert(g->protocol().amendment.ReqData.PositionEffect==work.PositionEffect);
    work.OrderPrice=24.75;
    assert(g->amend_report(11,{951,ITapTrade::APIORDER_MODIFY,work,0},109)==AmendResult::Accepted);
    auto match=F::trade("000001",sys1,"fill",4);
    match.PositionEffect=work.PositionEffect;
    assert(g->trade(11,match,110)==Outcome::Applied);
    assert(g->owner().exposure(10)->filled==4);
    if (native!=intent) {
      assert(g->tap_preview(Offset::Net).reason==Reason::Busy);
      assert(g->confirm(t,{702,4,4,true,true}));
      assert(g->tap_preview(Offset::Net).reason!=Reason::Busy);
    } else if (product=='N' && choice==Mode::Net) {
      // A fully filled native order has no held lots but can still be revised.
      assert(g->tap_preview(Offset::Open).reason==Reason::Busy);
      assert(g->confirm(t,{702,4,4,true,true}));
      assert(g->tap_preview(Offset::Open).reason==Reason::Allowed);
    }
  };
  const Risk::Initial flat{0,0,0,0,Rule::NetYesterdayFirst};
  const Risk::Initial prior{0,0,0,4,Rule::NetYesterdayFirst};
  run("default",'N',flat,Mode::FollowProduct,Offset::Net,Offset::Net);
  run("native-today",'T',{0,0,4,0},Mode::OpenClose,Offset::CloseToday,Offset::CloseToday);
  run("not-final",'N',flat,Mode::Net,Offset::Net,Offset::Net);
  run("net-open",'N',flat,Mode::OpenClose,Offset::Open,Offset::Net);
  run("net-close",'N',prior,Mode::OpenClose,Offset::Close,Offset::Net);
  run("net-today",'N',{0,0,4,0,Rule::NetYesterdayFirst},Mode::OpenClose,Offset::CloseToday,Offset::Net);
  run("wrong-open",'N',prior,Mode::OpenClose,Offset::Open,{},Reason::OppositePosition);
  run("wrong-close",'N',flat,Mode::OpenClose,Offset::Close,{},Reason::Insufficient);
  run("wrong-today",'N',{0,0,4,1,Rule::NetYesterdayFirst},Mode::OpenClose,Offset::CloseToday,{},Reason::AmbiguousDay);
  run("c-open",'C',{},Mode::Net,Offset::Net,Offset::Open);
  run("c-close",'C',{0,0,2,2,Rule::YesterdayFirst},Mode::Net,Offset::Net,Offset::Close);
  run("t-prior",'T',{0,0,2,4,Rule::YesterdayFirst},Mode::Net,Offset::Net,Offset::Close);
  run("t-today",'T',{0,0,4,0},Mode::Net,Offset::Net,Offset::CloseToday);
  run("t-split",'T',{0,0,2,2,Rule::YesterdayFirst},Mode::Net,Offset::Net,{},Reason::AmbiguousDay);
  run("c-flip",'C',{0,0,1,2,Rule::YesterdayFirst},Mode::Net,Offset::Net,{},Reason::Insufficient);
  run("hedge",'C',{1,0,0,4,Rule::YesterdayFirst},Mode::Net,Offset::Net,{},Reason::Hedged);
  run("c-today",'C',{0,0,4,0},Mode::OpenClose,Offset::CloseToday,{},Reason::Unsupported);
  run("missing",'N',prior,Mode::OpenClose,Offset::Unknown,{},Reason::InvalidIntent);
  run("conflict",'C',{},Mode::Net,Offset::Open,{},Reason::InvalidIntent);
  Risk net(b,{4,0,0,0,Rule::NetYesterdayFirst},2,8);
  Risk gross(b,{0,4,0,0,Rule::YesterdayFirst},2,8);
  assert(trader->select(tenant,id,Mode::OpenClose));
  const auto sell=[&](char product,Offset intent,const Risk& r) {
    return trader->decide(product,product=='N' ? Offset::Net : Offset::Open,intent,Side::Sell,4,r);
  };
  assert(sell('N',Offset::Open,net).reason==Reason::OppositePosition);
  assert(sell('N',Offset::CloseToday,net).native==Offset::Net);
  assert(trader->select(tenant,id,Mode::Net));
  assert(sell('C',Offset::Net,gross).native==Offset::Close);
  assert(sell('T',Offset::Net,gross).native==Offset::Close);
}

void net_guards(const std::filesystem::path& dir) {
  const auto b=F::binding();
  const auto mode=ITapTrade::TAPI_PositionEffect_NONE;
  const auto ready=[&](Text path,std::shared_ptr<ICounterEvidenceV1> evidence={}) {
    auto g=start(dir/path,Offset::Net,{0,0,0,2,Risk::CloseRule::NetYesterdayFirst},evidence);
    auto i=F::instrument();
    i.commodity.OpenCloseMode=ITapTrade::TAPI_CLOSE_MODE_NONE;
    assert(query<Instrument>(*g,Query::Instrument,1,i).native_close_mode=='N');
    assert(g->activate({b.scope,7,11,701,true}) && g->subscribe());
    return g;
  };
  auto evidence=std::make_shared<RejectFinal>();
  auto g=ready("reject-final",evidence);
  Ticket t{};
  assert(g->depth({11,1,103,104},F::depth(),105,105,t)==Step::Reserved);
  assert(g->submit(t,Id("000001"),106)==Step::Submitted);
  F::check_insert(g->protocol(),Offset::Net);
  NativeActionMapV1 ids(b,11,2);
  assert(ids.record(11,91,g->protocol().outgoing_action));
  auto work=F::order("000001",sys1,State::Working,0);
  ITapTrade::TapAPIOrderActionRsp rsp{ITapTrade::APIORDER_INSERT,&work};
  assert(!P::action_error(ids,11,91,7,&rsp));
  work.PositionEffect=mode;
  assert(P::action_error(ids,11,91,7,&rsp));
  assert(g->order(11,work,107)==Outcome::Applied);
  assert(g->cancel(t,801,108)==Step::CancelRequested);
  F::check_cancel(g->protocol(),sys1);
  auto gone=F::order("000001",sys1,State::Cancelled,0);
  gone.PositionEffect=mode;
  assert(g->order(11,gone,109)==Outcome::Applied);
  const auto& longs=g->positions().position(Direction::Long);
  const auto& shorts=g->positions().position(Direction::Short);
  assert(longs.pending_open==2 && shorts.frozen_yesterday==2);
  assert(!g->confirm(t,{702,0,3,true,true}) && evidence->attempted);
  assert(longs.pending_open==2 && shorts.frozen_yesterday==2);

  g.reset();
  auto refresh=ready("changed");
  auto changed=F::instrument();
  Request r{Query::Instrument,11,2};
  assert(refresh->query(r) && !refresh->page({r,true,0},&changed));
  assert(!refresh->rows(r) && refresh->stage()==Stage::Restricted);
  refresh.reset();
  auto wrong=ready("wrong-query");
  work.PositionEffect=ITapTrade::TAPI_PositionEffect_OPEN;
  r.kind=Query::Order;
  assert(wrong->query(r) && !wrong->page({r,true,0},&work) && !wrong->rows(r));
  wrong.reset();
  auto early=ready("wrong-fill");
  assert(early->depth({11,1,103,104},F::depth(),105,105,t)==Step::Reserved);
  assert(early->submit(t,Id("000001"),106)==Step::Submitted);
  // A conflicting effect must not be queued as an early trade.
  auto match=F::trade("000001",sys1,"N-fill",1);
  assert(early->trade(11,match,107)==Outcome::Frozen);
  assert(early->owner().exposure(10)->held==4 && !early->owner().exposure(10)->filled);
}
}
#endif

int main() {
#ifdef TEST_TAP
  char tmp[]="/tmp/tap-net-XXXXXX";
  assert(mkdtemp(tmp));
  net_guards(tmp);
  trader_choices(tmp);
  std::filesystem::remove_all(tmp);
  exercise_tap_mixed_modes();
  exercise_tap_trader_modes();
#endif
  return exercise_counter();
}

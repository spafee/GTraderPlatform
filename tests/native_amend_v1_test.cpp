#ifdef NDEBUG
#undef NDEBUG
#endif
#include "cqg_protocol_fixture_v1.hpp"
#include "ibkr_protocol_fixture_v1.hpp"
#ifdef GTRADER_COUNTER_ALL_NATIVE
#include "counter_routes_fixture_v1.hpp"
#include <gtrader/execution_projection/counter_routes_v1.hpp>
#include <filesystem>
#endif
#include <cassert>

namespace {
using namespace gtrader::execution_projection;
using namespace gtrader::execution_projection::counter;

template<class F>
AmendCommand start(typename F::Protocol& p,const Binding& b) {
  auto submit=CqgFixture::command(); // All four fixtures use the same route scope.
  submit.ticket.issuer=9;
  assert(p.login(b,F::login()) && p.insert(b,submit));
  const auto row=F::order("000001","1001",State::Partial,1);
  const auto order=p.decode(b,row);
  assert(order);
  AmendCommand c{submit.ticket,*order,301,1,3,99,
                 b.vendor==Vendor::Cqg ? Id("000002") : order->reference};
  typename F::Protocol offline;
  assert(!offline.amend(b,c));
  const auto refuse=[&](auto mutate) {
    auto bad=c;
    mutate(bad);
    assert(!p.amend(b,bad));
  };
  refuse([](auto& x){x.id=0;});
  refuse([](auto& x){x.revision=0;});
  refuse([](auto& x){x.current.system={};});
  refuse([](auto& x){x.current.state=State::CancelPending;});
  refuse([](auto& x){x.lots=x.current.filled;});
  refuse([](auto& x){x.lots=U(INT32_MAX)+1;});
  refuse([](auto& x){x.limit_ticks=1'000'000'001;});
  refuse([](auto& x){x.lots=x.current.lots; x.limit_ticks=x.current.limit_ticks;});
  refuse([&](auto& x){x.reference=b.vendor==Vendor::Cqg ? x.current.reference : Id("000002");});
  unsigned commits=0;
  const auto check_unpublished=[&] {
    if constexpr (F::Protocol::vendor==Vendor::Ibkr) assert(!p.amendment.order_id);
    if constexpr (F::Protocol::vendor==Vendor::Cqg) assert(p.outgoing.data().empty());
    if constexpr (F::Protocol::vendor==Vendor::Ctp) assert(!p.amendment.ActionFlag);
    if constexpr (F::Protocol::vendor==Vendor::Tap) assert(!p.amendment.ServerFlag);
  };
  const auto decline=[&] {
    ++commits;
    check_unpublished();
    return false;
  };
  auto bad=c;
  bad.lots=0;
  assert(!p.amend_if(b,bad,decline) && !commits);
  assert(!p.amend_if(b,c,decline) && commits==1);
  check_unpublished();
  // The existing wire checks below must see the original next request ID.
  assert(p.amend(b,c));
  return c;
}

void accepted(const std::optional<AmendReport>& row,const AmendCommand& c) {
  assert(row && row->state==AmendState::Accepted && !row->error &&
         row->previous==c.current.reference && row->reference==c.reference &&
         row->system==c.current.system && row->server==c.current.server &&
         row->side==c.current.side && row->offset==c.current.offset &&
         row->lots==c.lots && row->filled==c.current.filled && row->limit_ticks==c.limit_ticks &&
         row->id==(c.reference==c.current.reference ? c.id : 0));
}

void ibkr() {
  using F=IbkrFixture;
  auto b=F::binding();
  IbkrProtocol p;
  auto c=start<F>(p,b);
  const auto& x=p.amendment;
  assert(x.order_id==1 && x.client_id==17 && x.order_ref==c.reference &&
         x.contract==F::contract() && x.account==b.investor && x.total==3 && x.limit==24.75);
  assert(p.last_number()==1 && !p.action.order_id && p.input.total==4);
  IbkrProtocol::NativeAmend ack{c.id,{x,Id("Submitted"),1,2,1001,0}};
  accepted(p.decode_amend(b,ack),c);
  ++ack.order.terms.client_id;
  assert(!p.decode_amend(b,ack));
  ack.order=F::order("000001","1001",State::Partial,1);
  ack.modify_error=105;
  auto rejection=p.decode_amend(b,ack);
  assert(rejection && rejection->state==AmendState::Rejected && rejection->error==105);
  ack.modify_error=201;
  assert(!p.decode_amend(b,ack));
  ack.modify_error=0;
  ack.id=0;
  assert(!p.decode_amend(b,ack));
  c.reference=c.current.reference=Id("000002");
  assert(!p.amend(b,c) && !p.amendment.order_id && p.last_number()==1);
}

void cqg() {
  using F=CqgFixture;
  const auto b=F::binding();
  CqgProtocol p;
  auto c=start<F>(p,b);
  // Generated with protoc --encode=WebAPI_2.ClientMsg and CQG WebAPI 2.303.
  // One ModifyOrder, request 2, account 17, price 2475 and total qty 3.
  constexpr std::array<std::uint8_t,50> expected{
      26,48,8,2,26,41,10,4,49,48,48,49,16,34,26,6,48,48,48,48,48,49,34,6,48,
      48,48,48,48,50,72,214,38,146,1,6,8,216,224,161,186,6,186,1,2,8,6,184,1,1};
  assert(std::ranges::equal(p.outgoing.data(),expected));
  auto original=F::order("000001","1001",State::Partial,1);
  CqgProtocol::NativeAmend event{original,8,c.current.reference,c.reference,0,7};
  event.order.status=6;
  auto pending=p.decode_amend(b,event);
  assert(!p.decode(b,event.order) && pending && pending->state==AmendState::Pending);
  event.transaction_status=9;
  event.order.status=3;
  event.order.qty={3,0};
  event.order.scaled_limit_price=2475;
  assert(!p.decode_amend(b,event)); // ACK must update the accepted client order ID.
  event.order.cl_order_id=c.reference;
  assert(!p.decode_amend(b,event)); // It must also assign a new order_id.
  event.order.order_id=Id("2001");
  auto ack=p.decode_amend(b,event);
  accepted(ack,c);
  assert(ack->native_system==Id("2001"));
  event.order.orig_cl_order_id=c.current.reference;
  auto revised=p.decode(b,event.order);
  assert(revised && revised->native_system==ack->native_system && revised->system==Id("1001"));
  auto trade=F::trade("000002","1001","003",1);
  trade.order_id=Id("2001");
  auto execution=p.decode(b,trade);
  assert(execution && execution->system==revised->system &&
         execution->native_system==revised->native_system);
  assert(p.withdraw(b,F::cancellation(),*revised) && F::contains(p,"2001") &&
         !F::contains(p,"1001") && F::contains(p,"C-000002"));
  AmendCommand next{c.ticket,*revised,302,2,4,99,Id("000003")};
  assert(p.amend(b,next) && F::contains(p,"2001") && !F::contains(p,"1001") &&
         F::contains(p,"000002") && F::contains(p,"000003"));
  CqgProtocol::NativeAmend again{event.order,10,c.reference,next.reference,41,8};
  auto second=p.decode_amend(b,again);
  assert(second && second->state==AmendState::Rejected && second->native_system==Id("2001"));
  next.current.native_system={};
  assert(!p.amend(b,next));
  event.order=original;
  event.transaction_status=10;
  assert(!p.decode_amend(b,event));
  event.reject_code=41;
  auto reject=p.decode_amend(b,event);
  assert(reject && reject->state==AmendState::Rejected && reject->error==41);
  event.transaction_status=11;
  assert(!p.decode_amend(b,event));
  c.lots=c.current.lots;
  assert(p.amend(b,c) && p.outgoing.data().size()==45); // omitted qty
  c.lots=5;
  c.limit_ticks=c.current.limit_ticks;
  assert(p.amend(b,c) && p.outgoing.data().size()==47); // omitted price
  c.reference=Id("C-000001");
  assert(!p.amend(b,c) && p.outgoing.data().empty());
}

#ifdef GTRADER_COUNTER_ALL_NATIVE
void ctp() {
  using F=CtpFixture;
  const auto b=F::binding();
  CtpProtocol p;
  auto c=start<F>(p,b);
  const auto& x=p.amendment;
  assert(x.ActionFlag==THOST_FTDC_AF_Modify && x.VolumeChange==-1 &&
         x.OrderActionRef==301 && x.RequestID==p.input.RequestID+1 &&
         x.FrontID==3 && x.SessionID==4 && ticks(b,x.LimitPrice)==99 &&
         offline::read(x.OrderSysID)=="1001" && offline::read(x.OrderRef)=="000001" &&
         !p.action.ActionFlag && p.last_number()==1);
  CtpProtocol::NativeAmend event{x.OrderActionRef,F::order("000001","1001",State::Partial,1)};
  auto& row=event.order;
  row.OrderSubmitStatus=THOST_FTDC_OSS_ModifySubmitted;
  auto pending=p.decode_amend(b,event);
  assert(!p.decode(b,row) && pending && pending->state==AmendState::Pending);
  row.OrderSubmitStatus=THOST_FTDC_OSS_ModifyRejected;
  assert(!p.decode_amend(b,event));
  event.error=17;
  auto reject=p.decode_amend(b,event);
  assert(reject && reject->state==AmendState::Rejected && reject->error==17);
  row.OrderSubmitStatus=THOST_FTDC_OSS_Accepted;
  row.LimitPrice=x.LimitPrice;
  row.VolumeTotalOriginal=3;
  row.VolumeTotal=2;
  assert(!p.decode_amend(b,event));
  event.error=0;
  accepted(p.decode_amend(b,event),c);
  ++row.SessionID;
  assert(!p.decode_amend(b,event));
  c.lots=6;
  assert(p.amend(b,c) && p.amendment.VolumeChange==2);
  c.id=U(INT32_MAX)+1;
  assert(!p.amend(b,c) && !p.amendment.ActionFlag);
}

void tap() {
  using F=TapFixture;
  const auto b=F::binding();
  TapProtocol p;
  auto c=start<F>(p,b);
  const auto& x=p.amendment;
  assert(x.ServerFlag=='S' && offline::read(x.OrderNo)=="1001" &&
         offline::read(x.ReqData.RefString)=="000001" && x.ReqData.OrderPrice==24.75 &&
         x.ReqData.OrderQty==3 && x.ReqData.OrderMinQty==1 && !p.action.ServerFlag &&
         x.ReqData.PositionEffect==ITapTrade::TAPI_PositionEffect_OPEN);
  TapProtocol::NativeAmend event{c.id,ITapTrade::APIORDER_MODIFY,
                                 F::order("000001","1001",State::Partial,1),12};
  auto reject=p.decode_amend(b,event);
  assert(reject && reject->state==AmendState::Rejected && reject->error==12);
  event.error=0;
  auto& row=event.order;
  row.OrderState=ITapTrade::TAPI_ORDER_STATE_MODIFYING;
  auto pending=p.decode_amend(b,event);
  assert(!p.decode(b,row) && pending && pending->state==AmendState::Pending);
  row.OrderState=ITapTrade::TAPI_ORDER_STATE_PARTFINISHED;
  row.OrderQty=3;
  row.OrderPrice=24.75;
  accepted(p.decode_amend(b,event),c);
  event.action=ITapTrade::APIORDER_DELETE;
  assert(!p.decode_amend(b,event));
  event.action=ITapTrade::APIORDER_MODIFY;
  F::set(row.AccountNo,"other");
  assert(!p.decode_amend(b,event));
  c.current.server=0;
  assert(!p.amend(b,c) && !p.amendment.ServerFlag);
}

template<class F>
void native_route(const std::filesystem::path& dir) {
  using P=typename F::Protocol;
  using Step=BusinessStepV1;
  RouteFixtureV1<F> fixture;
  const auto b=F::binding();
  BusinessGroupConfigV1 cfg{{1,99,7,11},{route_partition(b,0,1)},{5,{}},{7,99,99,11,5},95,12,32};
  cfg.active_slots=1;
  cfg.memory_budget_bytes=1ULL<<23;
  MemoryBusinessGroupV1::Replay::Funding funding{cfg.group,10,b.reference.currency,90000,100,2};
  CounterRoutesV1::Route route{b,4,4};
  auto routes=CounterRoutesV1::start(cfg,{cfg.group,20241128,1,90},{2,1ULL<<27,18,8},
                                     {&funding,1},dir,{&route,1},1);
  assert(routes);
  auto* g=routes->attach<P>(0);
  assert(g && fixture.start(*g,b,7,11,701,true));
  Ticket ticket;
  assert(fixture.depth(*g,{11,1,103,104},105,105,ticket)==Step::Reserved);
  assert(fixture.submit(*g,ticket,1,106)==Step::Submitted && fixture.received(*g,1));
  assert(fixture.accept(*g,1,107)==Outcome::Applied);
  const Id ref("000001");
  assert(g->amend({ticket,901,1,3,99,ref},108)==AmendResult::Requested);
  assert((g->working(ticket)==WorkingTerms{ref,1,4,0,901,100,false}));
  assert(g->cancel(ticket,990,109)==Step::Refused);
  const auto& p=g->protocol();
  const auto& x=p.amendment;
  auto working=F::order(ref.view(),ref.view(),State::Working,0);
  auto cancelled=F::order(ref.view(),ref.view(),State::Cancelled,0);
  typename P::NativeAmend ack{};
  if constexpr (P::vendor==Vendor::Ctp) {
    assert(!p.action.ActionFlag && x.ActionFlag==THOST_FTDC_AF_Modify);
    working.VolumeTotalOriginal=working.VolumeTotal=4+x.VolumeChange;
    cancelled.VolumeTotalOriginal=cancelled.VolumeTotal=working.VolumeTotalOriginal;
    working.LimitPrice=cancelled.LimitPrice=x.LimitPrice;
    ack={x.OrderActionRef,working,0};
  } else {
    assert(!p.action.ServerFlag && x.ServerFlag=='S');
    working.OrderQty=cancelled.OrderQty=x.ReqData.OrderQty;
    working.OrderPrice=cancelled.OrderPrice=x.ReqData.OrderPrice;
    ack={901,ITapTrade::APIORDER_MODIFY,working,0};
  }
  assert(g->amend_report(11,ack,110)==AmendResult::Accepted);
  assert((g->working(ticket)==WorkingTerms{ref,2,3,0,0,99,false}));
  assert(g->amend_report(11,ack,111)==AmendResult::Replay);
  assert(g->cancel(ticket,990,112)==Step::CancelRequested);
  F::check_cancel(p,ref.view());
  assert(g->order(11,cancelled,113)==Outcome::Applied);
  // Even after a confirmed cancel the original reservation protects late fills.
  assert(g->owner().exposure(10)->held==4);
}
#endif
}

int main() {
  ibkr();
  cqg();
#ifdef GTRADER_COUNTER_ALL_NATIVE
  ctp();
  tap();
  char tmp[]="/tmp/native-amend-XXXXXX";
  assert(mkdtemp(tmp));
  const std::filesystem::path dir(tmp);
  native_route<CtpFixture>(dir/"ctp");
  native_route<TapFixture>(dir/"tap");
  std::filesystem::remove_all(dir);
#endif
}

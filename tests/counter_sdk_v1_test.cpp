#ifdef NDEBUG
#undef NDEBUG
#endif
#include "in_memory_execution_fixture.hpp"
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#ifdef TEST_CTP
#include <gtrader/execution_projection/ctp_order_v1.hpp>
#else
#include <gtrader/execution_projection/tap_order_v1.hpp>
#endif
#include <cstdlib>

using namespace gtrader;
using namespace execution_projection;
using namespace offline;
using S=ContinuousTradingV1;
using B=BusinessStepV1;
#ifdef TEST_CTP
struct Fixture {
  CtpOrderV1 adapter;
  CThostFtdcOrderField r{};
  CThostFtdcTradeField t{};
  void start(const MemoryScopeV1& s,const Fact& f) {
    auto x=adapter.submit(s,f,0.2,"9999","A","SHFE","rb2501","000001",3,4);
    assert(x && x->VolumeTotalOriginal==4 && x->LimitPrice==f.plan.limit_price_ticks*0.2 &&
           x->Direction==THOST_FTDC_D_Buy && x->OrderPriceType==THOST_FTDC_OPT_LimitPrice);
    auto common=[&](auto& row) {
      assert(put(row.TradingDay,"20241128") && put(row.BrokerID,"9999") &&
             put(row.InvestorID,"A") && put(row.ExchangeID,"SHFE") &&
             put(row.InstrumentID,"rb2501") && put(row.OrderRef,"000001") &&
             put(row.OrderSysID," 001"));
      row.Direction=x->Direction;
    };
    common(r);
    common(t);
    r.FrontID=3;
    r.SessionID=4;
    r.VolumeTotalOriginal=4;
    r.LimitPrice=x->LimitPrice;
    r.CombOffsetFlag[0]=t.OffsetFlag=THOST_FTDC_OF_Open;
    r.CombHedgeFlag[0]=t.HedgeFlag=THOST_FTDC_HF_Speculation;
    r.OrderStatus=THOST_FTDC_OST_NoTradeQueueing;
    r.OrderSubmitStatus=THOST_FTDC_OSS_Accepted;
    t.Volume=1;
    t.Price=99*0.2;
    assert(put(t.TradeID,"000123"));
  }
  void cancel(const Fact& f) {
    auto x=adapter.cancel(f);
    assert(x && x->FrontID==3 && x->SessionID==4 && read(x->OrderSysID)==" 001" &&
           x->ActionFlag==THOST_FTDC_AF_Delete);
    r.OrderStatus=THOST_FTDC_OST_Canceled;
    r.VolumeTraded=1;
  }
  void missing() { r.OrderStatus=THOST_FTDC_OST_AllTraded; r.VolumeTraded=4; }
  void off_tick() { t.Price+=0.01; }
  void conflict() { t.Volume=2; }
  void foreign() { ++r.SessionID; }
  void reject() {
    r.OrderStatus=THOST_FTDC_OST_Canceled;
    r.OrderSubmitStatus=THOST_FTDC_OSS_InsertRejected;
  }
};
#else
#include "tap_fixture_v1.hpp"
#endif

int main() {
  char tmp[]="/tmp/counter-sdk-XXXXXX";
  assert(mkdtemp(tmp));
  {
    test::MemoryFixture f;
    BusinessGroupConfigV1 a{{1,99,7,11},{},{5,{}},{7,99,99,11,5},95,12,32};
    BusinessPartitionV1 p{{1,10,7,99,31,90,7,42,20241128,300,20,3,7},
        f.strategy,f.reference,902,1,802,602,8,91,43,1,{}};
    p.order_capacity=p.strategy.max_sequence=1;
    a.partitions.push_back(p);
    a.active_slots=2;
    MemoryBusinessGroupV1::Replay::Funding terms{a.group,10,p.reference.currency,900,100,2};
    auto s=S::start(a,{a.group,20241128,1,90},{4,1ULL<<30,18,100},{&terms,1},
                    std::filesystem::path(tmp)/"segment");
    S::Handle h{};
    Fact order{},cancel{};
    auto q=f.quote(1);
    q.exchange_time_ns=103;
    q.receive_time_ns=104;
    assert(s && s->quote(0,q,105,105,h)==B::Reserved);
    assert(s->submit(h,106,order)==B::Submitted);
    Fixture x;
    x.start(p.scope,order);
    auto report=[&](Update u,U now) {
      assert(u.result==Result::Emit && s->report(h,p.scope,u.fact,now)==B::Reported);
    };
    report(x.adapter.order(x.r,{2,701}),107);
    report(x.adapter.trade(x.t,{3,702}),108);
    assert(x.adapter.trade(x.t,{4,703}).result==Result::Duplicate);
    assert(s->position(10,7,99)==1 && s->cancel(h,801,109,cancel)==B::CancelRequested);
    x.cancel(cancel);
    report(x.adapter.order(x.r,{4,703}),110);
    // Retain the residual until the late-fill window is reconciled.
    assert(s->position(10,7,99)==1 && s->exposure(10)->held==3);
    x.conflict();
    assert(x.adapter.trade(x.t,{5,704}).result==Result::Frozen);
    Fixture other;
    other.start(p.scope,order);
    other.foreign();
    assert(other.adapter.order(other.r,{2,701}).result==Result::Frozen);
    assert(!other.adapter.cancel(cancel));
    Fixture gap;
    gap.start(p.scope,order);
    gap.missing();
    assert(gap.adapter.order(gap.r,{2,701}).result==Result::Frozen);
    Fixture disconnected;
    disconnected.start(p.scope,order);
    disconnected.adapter.freeze();
    assert(disconnected.adapter.order(disconnected.r,{2,701}).result==Result::Frozen);
    assert(!disconnected.adapter.cancel(cancel));
    Fixture bad;
    bad.start(p.scope,order);
    assert(bad.adapter.order(bad.r,{2,701}).result==Result::Emit);
    bad.off_tick();
    assert(bad.adapter.trade(bad.t,{3,702}).result==Result::Frozen);
    Fixture rejected;
    rejected.start(p.scope,order);
    rejected.reject();
    assert(rejected.adapter.order(rejected.r,{2,701}).fact.kind==Kind::Rejected);
  }
  std::filesystem::remove_all(tmp);
}

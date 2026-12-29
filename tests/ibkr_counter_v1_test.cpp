#define TEST_IBKR
#include "counter_scenario_v1.hpp"
#include <cmath>
#include <limits>

namespace {
void tick_quotes() {
  const auto b=F::binding();
  P p;
  assert(p.login(b,F::login()) && p.subscription(b,true));
  auto d=F::depth();
  d.bid=std::nextafter(d.bid,0.);
  const auto raw=p.decode(b,d);
  const auto book=p.decode_ticks(b,d);
  assert(raw && raw->bid==d.bid && raw->ask==d.ask);
  assert(book && book->bid==98 && book->ask==99 &&
         book->bid_lots==d.bid_size && book->ask_lots==d.ask_size);
  auto wrong=b;
  wrong.contract=Id("ESH5");
  assert(!p.decode_ticks(wrong,d) && !p.decode(wrong,d));
  auto other=F::instrument();
  ++other.contract.con_id;
  assert(!p.decode(b,other));
  for (const double bad:{0.,24.51,std::numeric_limits<double>::quiet_NaN()}) {
    d.bid=bad;
    assert(!p.decode_ticks(b,d) && !p.decode(b,d));
  }
  d=F::depth();
  d.ask=std::numeric_limits<double>::infinity();
  assert(!p.decode_ticks(b,d) && !p.decode(b,d));

  // Distinct doubles can normalize to a locked book. The gateway must
  // still reject it and invalidate any previous quote.
  struct Sink final:IReportSink { bool apply(const Report&) override { return false; } } sink;
  OfflineGatewayV1<P> g(b,sink,1,1,4);
  assert(g.connect(11) && g.login(11,F::login()) && g.activate({b.scope,1,11,1,true}) &&
         g.subscribe() && g.depth({11,1,103,104},F::depth()) && g.latest());
  d=F::depth();
  d.ask=std::nextafter(d.bid,25.);
  const auto locked=p.decode_ticks(b,d);
  assert(locked && locked->bid==locked->ask && p.decode(b,d));
  assert(!g.depth({11,2,105,106},d) && !g.latest() && g.stage()==Stage::Restricted &&
         g.restriction()==Restriction::MarketData);
}
}

int main() {
  tick_quotes();
  return exercise_counter();
}

#pragma once

#include <gtrader/execution_projection/counter_recovery_v1.hpp>

#include <cassert>
#include <sstream>

namespace gtrader::execution_projection::live_test {
// One offline account, one original session, buys only. Serialize the
// parsed, reconciled responses as well as the receiver's original query.
// A READY message with just the two risk totals cannot authorize a handoff.
inline std::string response(const CounterSnapshotV1& q) {
  std::ostringstream out;
  out<<"CUT";
  for (const auto& end:q.ends) out<<' '<<end.cut;
  for (const auto& o:q.orders) {
    assert(o.status==CounterOrderStatusV1::Working || o.status==CounterOrderStatusV1::Filled);
    out<<" ORDER "<<o.client.order_ref<<' '<<o.order_sys_id<<' '<<o.lots<<' '<<o.limit_ticks
       <<' '<<o.filled<<' '<<o.working
       <<(o.status==CounterOrderStatusV1::Working ? " working" : " filled");
  }
  out<<" TRADES "<<q.trades.size();
  for (const auto& t:q.trades)
    out<<' '<<t.order_sys_id<<' '<<t.order_ref<<' '<<t.trade_id<<' '<<t.lots<<' '<<t.price_ticks;
  const auto& p=q.position.value();
  const auto& f=q.funds.value();
  out<<" POSITION "<<p.long_today<<' '<<p.used_margin<<' '<<p.frozen_margin
     <<" FUNDS "<<f.balance<<' '<<f.available<<' '<<f.current_margin<<' '<<f.frozen_margin
     <<' '<<f.frozen_commission<<' '<<f.commission;
  return out.str();
}
} // namespace gtrader::execution_projection::live_test

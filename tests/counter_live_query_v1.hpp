#pragma once

#include <gtrader/execution_projection/counter_recovery_v1.hpp>

#include <cassert>
#include <sstream>
#include <string>

namespace gtrader::execution_projection::live_test {
// The standby's pre-failure prefix and the receiver consume the same
// original wire command. Neither may recreate it from a later query.
inline MemoryRouteFactV1 parse_command(const std::string& line,const CounterReferenceRangeV1& numbers,
                                       const MemoryRouteFactV1* cancelled=nullptr) {
  using Kind=MemoryRouteKindV1;
  std::istringstream input(line);
  MemoryRouteFactV1 item{};
  auto& p=item.plan;
  unsigned kind{},side{};
  std::uint64_t original{};
  std::string tag;
  assert(input>>tag>>kind>>item.quote_sequence>>item.event_id>>item.cancel_request_id
              >>p.plan_id>>p.intent_id>>p.tenant_id>>p.account_id>>p.order_id>>p.order_revision
              >>p.reservation_id>>p.venue_id>>p.instrument_id>>p.lots>>p.risk_token>>side
              >>p.limit_price_ticks>>p.expected_venue_session_id>>original);
  assert(tag=="ORDER" && !(input>>tag) && (kind==1 || kind==4) && side==1);
  item.kind=static_cast<Kind>(kind);
  p.side=contracts::Side::Buy;
  if (item.kind==Kind::Submit) item.lots=p.lots;
  // Only a verified, injective single-strategy range can regenerate the
  // original number from an immutable accepted submit without a side map.
  assert(bool(cancelled)==(item.kind==Kind::CancelRequest));
  assert(numbers.reference(cancelled?*cancelled:item)==original);
  return item;
}

// One offline account, one original session, buys only. Serialize the
// parsed, reconciled responses as well as the receiver's original query.
// A READY message with just the two risk totals cannot authorize a handoff.
inline std::string response(const CounterSnapshotV1& q) {
  std::ostringstream out;
  out<<"CUT";
  for (const auto& end:q.ends) out<<' '<<end.cut;
  for (const auto& o:q.orders) {
    using Status=CounterOrderStatusV1;
    assert(o.status==Status::Working || o.status==Status::Filled || o.status==Status::Cancelled);
    out<<" ORDER "<<o.client.order_ref<<' '<<o.order_sys_id<<' '<<o.lots<<' '<<o.limit_ticks
       <<' '<<o.filled<<' '<<o.working
       <<(o.status==Status::Working ? " working" : o.status==Status::Filled ? " filled" : " cancelled");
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

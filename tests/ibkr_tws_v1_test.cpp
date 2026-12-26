#ifdef NDEBUG
#undef NDEBUG
#endif
#include "ibkr_protocol_fixture_v1.hpp"
#include <gtrader/execution_projection/ibkr_tws_v1.hpp>

namespace ib=gtrader::execution_projection::counter;
using API=ib::IbkrTwsV1;

// Opaque synthetic token. No conversion of BID bits to an integer quantity.
static std::optional<ib::U> quantity(::Decimal value) {
  if (value==42) return 1;
  return {};
}

int main() {
  using F=ib::IbkrFixture;
  auto b=F::binding();
  ib::IbkrProtocol protocol;
  assert(protocol.login(b,F::login()));
  ::ContractDetails d;
  d.contract=API::instrument(F::contract());
  d.contract.multiplier="50";
  d.minTick=0.25;
  auto i=API::details(d,true);
  assert(i && protocol.decode(b,*i));
  d.contract.multiplier="50.1";
  assert(!API::details(d,true));
  d.contract.multiplier="50";
  ::TickAttribBidAsk a{};
  auto depth=API::bid_ask(1,24.5,24.75,42,42,a,quantity);
  assert(depth && protocol.subscription(b,true) && protocol.decode(b,*depth));
  assert(!API::bid_ask(1,24.5,24.75,42,UNSET_DECIMAL,a,quantity));
  ::Execution e;
  e.acctNumber="DU001";
  e.orderRef="000001";
  e.orderId=1;
  e.clientId=17;
  e.permId=1001;
  e.liquidation=0;
  e.shares=42;
  e.price=24.75;
  e.exchange="CME";
  e.side="BOT";
  e.execId="00017b0e.65da4d31.01.01";
  auto trade=API::execution(d.contract,e,quantity);
  assert(trade);
  auto row=protocol.decode(b,*trade);
  assert(row && row->execution.view()==e.execId);
  ++e.shares;
  assert(!API::execution(d.contract,e,quantity));
#ifdef GTRADER_TEST_IBKR_ORDER
  // Construct a native value, never an API client. The Decimal conversion
  // is a reversible fixture token, not an interpretation of the BID bits.
  auto encode=[](ib::U lots)->std::optional<::Decimal> { return lots+101; };
  auto whole=[](::Decimal token)->std::optional<ib::U> {
    if (token<101 || token>105) return {};
    return token-101;
  };
  auto order=F::order("000001","1001",ib::State::Working,0);
  ::Order preview;
  assert(API::preview(order.terms,preview,encode,whole) && !preview.transmit);
  auto status=API::order_status(d.contract,preview,17,1,1001,"Submitted",101,105,0,whole);
  assert(status && protocol.decode(b,*status));
  assert(!API::order_status(d.contract,preview,18,1,1001,"Submitted",101,105,0,whole));
  assert(!API::preview(order.terms,preview,nullptr,whole) && !preview.transmit);
#endif
  d.contract.secType="BAG";
  assert(!API::contract(d.contract));
}

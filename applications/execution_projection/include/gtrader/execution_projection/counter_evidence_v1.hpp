#pragma once
#include <gtrader/execution_projection/counter_position_risk_v1.hpp>
#include <gtrader/runtime/owner_replay_v1.hpp>

namespace gtrader::execution_projection::counter {

// A transport-independent record of the counter boundary. Never contains
// credentials or a process-local ticket issuer. Inputs and observations
// are separate so a cold transition cannot consult its expected outcome.
enum class CounterActionV1 : U {
  Bind=1,Reserve,Submit,Accepted,Rejected,Fill,Cancel,Cancelled,
  Correct,Final,OrderNotice,TradeNotice,Failure,Disconnected,QueryEvidence,Isolated,Amend,AmendNotice,
  Withdraw,Receipt,Retire
};
enum class CounterOriginV1 : U { Owner=1,Push,Query };
struct CounterEventV1 {
  CounterActionV1 action{};
  CounterOriginV1 origin{CounterOriginV1::Owner};
  Scope scope{};
  Vendor vendor{};
  U segment{},route{},connection{},order{},event{},sequence{},target{},cancel{},lots{};
  Amount ticks{};
  Side side{};
  Offset offset{};
  Id reference,system,execution;
  char server{};
  U revision{},predecessor{},correction{},producer{},epoch{};
  U day{},opening{},margin{},fee{};
  CounterPositionRiskV1::Initial initial{};
  CounterPositionRiskV1::Finality finality{};
  U state{},cumulative{},request{},published{};
  // Native order identity and status. Never assume these are the same
  // as a local connection generation or a normalized status enum.
  int front{},session{};
  char native_state{},native_submit{};
  bool operator==(const CounterEventV1&) const=default;
};

// Retire reuses the CJV1 numeric words. The three factors and scale
// convert a signed mark-to-fill difference to the account's minor units.
// Receipt carries the confirmed key in {request,segment,revision,published};
// the owner manifest supplies tenant and group partition for both actions.
inline void counter_units_v1(CounterEventV1& e,const contracts::MarketReferenceV1& reference) {
  const auto& i=reference.instrument;
  e.margin=U(i.price_tick.coefficient);
  e.fee=U(i.lot_size.coefficient);
  e.lots=U(i.contract_multiplier.coefficient);
  e.state=U(9+i.price_tick.scale+i.lot_size.scale+i.contract_multiplier.scale-
            reference.currency.minor_units);
  e.revision=i.revision;
}

struct CounterViewV1 {
  U held{},filled{},commission{},used_margin{},frozen_margin{},frozen_fees{},available{};
  Amount position{};
  CounterPositionRiskV1::Buckets longs{},shorts{};
  bool operator==(const CounterViewV1&) const=default;
};
using CounterRecordV1=runtime::OwnerRecordV1<CounterEventV1,CounterViewV1>;
struct ICounterEvidenceV1 {
  virtual ~ICounterEvidenceV1()=default;
  virtual void warm_next() const noexcept {}
  virtual bool failed() const noexcept { return false; }
  // A successfully sealed stream has no loss but cannot take new risk.
  virtual bool writable() const noexcept { return !failed(); }
  // One new owner command, sampled in memory. Never gate incoming evidence.
  virtual bool can_admit() const noexcept { return writable(); }
  // Only a sink supporting complete, contiguous handoff groups may recycle.
  virtual bool can_checkpoint(U) const noexcept { return false; }
  virtual bool append(const CounterEventV1&,const CounterViewV1&,U now) noexcept=0;
};
}

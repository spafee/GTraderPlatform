#pragma once
#include <gtrader/execution_projection/counter_position_risk_v1.hpp>
#include <gtrader/runtime/owner_replay_v1.hpp>

namespace gtrader::execution_projection::counter {

// A transport-independent record of the counter boundary. Never contains
// credentials or a process-local ticket issuer. Inputs and observations
// are separate so a cold transition cannot consult its expected outcome.
enum class CounterActionV1 : U {
  Bind=1,Reserve,Submit,Accepted,Rejected,Fill,Cancel,Cancelled,
  Correct,Final,OrderNotice,TradeNotice,Failure,Disconnected,QueryEvidence,Isolated,Amend,AmendNotice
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

struct CounterViewV1 {
  U held{},filled{},commission{},used_margin{},frozen_margin{},frozen_fees{},available{};
  Amount position{};
  CounterPositionRiskV1::Buckets longs{},shorts{};
  bool operator==(const CounterViewV1&) const=default;
};
using CounterRecordV1=runtime::OwnerRecordV1<CounterEventV1,CounterViewV1>;
struct ICounterEvidenceV1 {
  virtual ~ICounterEvidenceV1()=default;
  virtual bool append(const CounterEventV1&,const CounterViewV1&,U now) noexcept=0;
};
}

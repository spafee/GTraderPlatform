#pragma once
#include <gtrader/execution_projection/counter_model_v1.hpp>
#include <span>

namespace gtrader::execution_projection::counter {
// One owner drives each offline instance. All views expire on a new
// request, loss of session or destruction. No interface owns credentials.
struct ISessionGateway {
  virtual ~ISessionGateway()=default;
  virtual const Binding& binding() const=0;
  virtual Stage stage() const=0;
  virtual Ticket identify(U order) const=0;
  virtual Restriction restriction() const=0;
  virtual bool connect(U connection)=0;
  virtual void disconnect()=0;
  virtual bool activate(const Permit&)=0;
};
struct ITradeGateway {
  virtual ~ITradeGateway()=default;
  virtual bool submit(const Submit&)=0;
  virtual bool cancel(const Cancel&)=0;
};
// Deliberately owner-facing. Bare SDK adapters have no amendment authority.
struct IAmendGateway {
  virtual ~IAmendGateway()=default;
  virtual AmendResult amend(const Amend&,U now)=0;
  virtual AmendResult amend_unknown(Ticket,U id,U now)=0;
  virtual std::optional<WorkingTerms> working(Ticket) const=0;
};
struct IMarketDataGateway {
  virtual ~IMarketDataGateway()=default;
  virtual bool subscribe()=0;
  virtual bool unsubscribe()=0;
  virtual const Quote* latest() const=0;
};
struct IQueryGateway {
  virtual ~IQueryGateway()=default;
  virtual bool query(Request)=0;
  // Empty completed result and incomplete result are distinct. These are
  // individual query observations, never a shared recovery cut.
  virtual std::optional<std::span<const Row>> rows(Request) const=0;
};
struct IReportSink {
  virtual ~IReportSink()=default;
  // Observe valid decoded notifications before deduplication or deferral.
  // Observation cannot acknowledge a trade or authorize order entry.
  virtual bool status_id(const Id&,U) { return true; }
  virtual void notice(const Order&) {}
  virtual void notice(const Trade&) {}
  // Only positive acknowledgement by the original owner advances the stream.
  virtual bool apply(const Report&)=0;
};
struct ICounterGateway:ISessionGateway,ITradeGateway,IMarketDataGateway,IQueryGateway {};
}

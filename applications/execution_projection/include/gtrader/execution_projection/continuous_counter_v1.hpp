#pragma once
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <gtrader/execution_projection/offline_gateway_v1.hpp>

namespace gtrader::execution_projection::counter {

// One continuous owner and one bound SDK adapter for an offline segment.
// No public method accepts a fabricated outbound Fact. Only the owner
// creates reservations, order identities, cancel requests and reports.
template<class Protocol>
class ContinuousCounterV1 final:private IReportSink,public IMarketDataGateway,public IQueryGateway {
  using Owner=ContinuousTradingV1;
  using Step=BusinessStepV1;
  std::unique_ptr<Owner> owner_;
  OfflineGatewayV1<Protocol> gateway_;
  U now_{},segment_{},lots_{},unreserved_{};
  ContinuousCounterV1(std::unique_ptr<Owner> owner,Binding binding,U segment,
                      std::size_t orders,std::size_t rows,std::size_t fills,U lots)
      :owner_(std::move(owner)),gateway_(std::move(binding),*this,orders,rows,fills),segment_(segment),lots_(lots),unreserved_(fills) {}
  bool apply(const Report& r) override {
    return owner_->report({r.ticket.segment,r.ticket.order},r.scope,r.fact,now_)==Step::Reported;
  }
public:
  static std::unique_ptr<ContinuousCounterV1> start(
      Binding binding,BusinessGroupConfigV1 config,Owner::Permit permit,Owner::Limits limits,
      const MemoryBusinessGroupV1::Replay::Funding& funding,const std::filesystem::path& archive,
      std::size_t query_rows,std::size_t fill_budget=0) {
    if (!binding.valid() || binding.vendor!=Protocol::vendor || config.partitions.size()!=1 ||
        !query_rows || permit.scope!=config.group || permit.day!=binding.scope.trading_day) return {};
    const auto& p=config.partitions.front();
    const auto capacity=p.order_capacity ? p.order_capacity : p.strategy.max_sequence;
    if (p.scope!=binding.scope || p.reference!=binding.reference ||
        funding.account!=p.scope.account_id || funding.currency!=p.reference.currency ||
        !capacity) return {};
    if (!p.strategy.lots || capacity>SIZE_MAX/p.strategy.lots) return {};
    const auto lots=p.strategy.lots;
    const auto fills=fill_budget ? fill_budget : capacity*p.strategy.lots;
    if (fills<p.strategy.lots || capacity>(SIZE_MAX-fills)/8) return {};
    auto owner=Owner::start(std::move(config),permit,limits,{&funding,1},archive);
    if (!owner) return {};
    return std::unique_ptr<ContinuousCounterV1>(new ContinuousCounterV1(
        std::move(owner),std::move(binding),permit.scope.generation,capacity,query_rows,fills,lots));
  }

  const Owner& owner() const { return *owner_; }
  const Protocol& protocol() const { return gateway_.protocol(); }
  Restriction restriction() const { return gateway_.restriction(); }
  Outcome action_error(const NativeActionError& e) { return gateway_.action_error(e); }
  std::optional<NativeActionError> action_failure(Ticket t,bool cancel) const {
    return gateway_.action_failure(t,cancel);
  }
  Stage stage() const { return gateway_.stage(); }
  bool connect(U connection) { return gateway_.connect(connection); }
  void disconnect() { gateway_.disconnect(); }
  bool login(U connection,const typename Protocol::Login& l) { return gateway_.login(connection,l); }
  bool activate(const Permit& p) { return p.segment==segment_ && gateway_.instrument_ready() && gateway_.activate(p); }
  SessionEvent admin(U connection,Text bytes) requires requires(Protocol& p) { p.admin(bytes); } {
    return gateway_.admin(connection,bytes);
  }
  bool subscribe() override { return gateway_.subscribe(); }
  bool unsubscribe() override { return gateway_.unsubscribe(); }
  const Quote* latest() const override { return gateway_.latest(); }
  bool query(Request r) override { return gateway_.query(r); }
  std::optional<std::span<const Row>> rows(Request r) const override { return gateway_.rows(r); }
  template<class T> bool page(Page p,const T* row) { return gateway_.page(p,row); }
  bool end(Page p) { return gateway_.end(p); }

  Step depth(Clock c,const typename Protocol::Depth& depth,U evaluated,U now,Ticket& t) {
    t={};
    if (stage()!=Stage::Ready || lots_>unreserved_ || !gateway_.instrument_ready() || !gateway_.depth(c,depth)) return Step::Refused;
    Owner::Handle h{};
    const auto step=owner_->quote(0,*gateway_.latest(),evaluated,now,h);
    if (step==Step::Reserved) {
      if (h.segment!=segment_) return Step::Isolated;
      unreserved_-=lots_;
      t=gateway_.identify(h.order);
    }
    return step;
  }
  Step submit(Ticket t,Id reference,U now) {
    if (stage()!=Stage::Ready || !gateway_.instrument_ready() || !reference || !gateway_.owns(t)) return Step::Refused;
    Fact command{};
    const auto step=owner_->submit({t.segment,t.order},now,command);
    if (step!=Step::Submitted) return step;
    if (gateway_.submit({t,command,reference,Offset::Open})) return step;
    // The original reservation may already be outstanding. Never issue
    // a replacement or release it in response to an encoding failure.
    disconnect();
    return Step::Isolated;
  }
  Step cancel(Ticket t,U id,U now) {
    if (!gateway_.owns(t)) return Step::Refused;
    Fact command{};
    const auto step=owner_->cancel({t.segment,t.order},id,now,command);
    if (step!=Step::CancelRequested) return step;
    if (gateway_.cancel({t,command})) return step;
    disconnect();
    return Step::Isolated;
  }
  Outcome order(U connection,const typename Protocol::NativeOrder& r,U now) {
    now_=now;
    return gateway_.order(connection,r);
  }
  Outcome trade(U connection,const typename Protocol::NativeTrade& r,U now) {
    now_=now;
    return gateway_.trade(connection,r);
  }
};
}

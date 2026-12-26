#pragma once
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <gtrader/execution_projection/offline_gateway_v1.hpp>
#include <gtrader/execution_projection/counter_position_risk_v1.hpp>

namespace gtrader::execution_projection::counter {

// When several strategies share a native session they also share its ID
// namespaces. A per-adapter check alone cannot reject a sibling collision.
class CounterSessionIdsV1 final {
  runtime::FixedIndexV1<11> ids_;
public:
  explicit CounterSessionIdsV1(std::size_t n):ids_(n) {}
  bool claim(Id id,U order,U kind,char server=0) {
    if (!id) return false;
    std::array<U,11> key{};
    const auto bytes=id.view();
    std::memcpy(key.data(),bytes.data(),bytes.size());
    key.back()=kind*256+static_cast<unsigned char>(server);
    if (auto prior=ids_.find(key)) return *prior==order;
    return ids_.insert(key,order);
  }
  bool report(const Report& r) {
    return (!r.system || claim(r.system,r.ticket.order,2,r.server)) &&
           (!r.execution || claim(r.execution,r.ticket.order,3));
  }
};

// Cold registration assigns disjoint report ranges. The retired adapter
// keeps its own ticket issuer for late reports and permitted cancels.
struct CounterSegmentV1 {
  struct Range { U first,end; };
  std::vector<Range> issued;
  bool active{};
  U until{};
  bool current(U now) const { return active && (!until || now<until); }
  bool available(U first,U count) const {
    return first && count<=UINT64_MAX-first &&
      std::ranges::none_of(issued,[&](const Range& r){
        return first<r.end && r.first<first+count;
      });
  }
};

// One bound SDK adapter on a single-owner event loop.
// No public method accepts a fabricated outbound Fact. Only the owner
// creates reservations, order identities, cancel requests and reports.
template<class Protocol>
class ContinuousCounterV1 final:private IReportSink,public IMarketDataGateway,public IQueryGateway {
  using Owner=ContinuousTradingV1;
  using Step=BusinessStepV1;
  friend class CounterRoutesV1;
  std::shared_ptr<Owner> owner_;
  CounterSegmentV1* segment_gate_{};
  CounterSessionIdsV1* shared_ids_{};
  unsigned char* account_stop_{};
  bool owns(Ticket t) const {
    return gateway_.owns(t) && positions_->owns(gateway_.binding().scope,t);
  }
  bool stopped() const { return account_stop_ && *account_stop_; }
  void check_account() {
    if (account_stop_ && (stage()==Stage::Frozen ||
        (stage()==Stage::Restricted && restriction()==Restriction::QueryFailure)))
      *account_stop_=1;
  }
  std::size_t index_{},event_count_{};
  bool current(U now) const { return !segment_gate_ || segment_gate_->current(now); }
  OfflineGatewayV1<Protocol> gateway_;
  using Risk=CounterPositionRiskV1;
  std::shared_ptr<Risk> positions_;
  U now_{},segment_{},lots_{},unreserved_{};
  const Side side_;
  const Offset offset_;
  ContinuousCounterV1(std::shared_ptr<Owner> owner,Binding binding,U segment,
                      std::size_t orders,std::size_t rows,std::size_t fills,U lots,
                      Side side,Offset offset,std::shared_ptr<Risk> risk,std::size_t corrections)
      :owner_(std::move(owner)),gateway_(std::move(binding),*this,orders,rows,fills+corrections,16,corrections),
       positions_(std::move(risk)),segment_(segment),lots_(lots),unreserved_(fills),
       side_(side),offset_(offset) {
    event_count_=orders*2+fills+corrections;
  }
  bool apply(const Report& r) override {
    return owns(r.ticket) && r.offset==offset_ &&
           (!shared_ids_ || shared_ids_->report(r)) &&
           owner_->report({r.ticket.segment,r.ticket.order},r.scope,r.fact,now_)==Step::Reported &&
           positions_->apply(r);
  }
public:
  static std::unique_ptr<ContinuousCounterV1> start(
      Binding binding,BusinessGroupConfigV1 config,Owner::Permit permit,Owner::Limits limits,
      const MemoryBusinessGroupV1::Replay::Funding& funding,const std::filesystem::path& archive,
      std::size_t query_rows,std::size_t fill_budget=0,
      Offset offset=Offset::Open,Risk::Initial initial={}) {
    if (!binding.valid() || binding.vendor!=Protocol::vendor || config.partitions.size()!=1 ||
        !query_rows || permit.scope!=config.group || permit.day!=binding.scope.trading_day) return {};
    const auto& p=config.partitions.front();
    const auto capacity=p.order_capacity ? p.order_capacity : p.strategy.max_sequence;
    if (p.scope!=binding.scope || p.reference!=binding.reference ||
        funding.account!=p.scope.account_id || funding.currency!=p.reference.currency ||
        !capacity) return {};
    if (!p.strategy.lots || capacity>SIZE_MAX/p.strategy.lots) return {};
    const auto lots=p.strategy.lots;
    const auto side=p.strategy.side;
    const auto fills=fill_budget ? fill_budget : capacity*p.strategy.lots;
    if (fills<p.strategy.lots || capacity>(SIZE_MAX-fills)/8) return {};
    if (!capabilities(binding.vendor).supports(offset) ||
        p.correction_capacity>(SIZE_MAX-fills)/capacity/2) return {};
    const auto corrections=capacity*p.correction_capacity;
    if (capacity>(SIZE_MAX-fills-corrections)/8) return {};
    auto risk=std::make_shared<Risk>(binding,initial,capacity,fills+2*corrections);
    if (risk->frozen()) return {};
    auto owner=Owner::start(std::move(config),permit,limits,{&funding,1},archive);
    if (!owner) return {};
    return std::unique_ptr<ContinuousCounterV1>(new ContinuousCounterV1(
        std::move(owner),std::move(binding),permit.scope.generation,capacity,query_rows,fills,lots,side,offset,std::move(risk),corrections));
  }

  const Risk& positions() const { return *positions_; }
  // Independent reconciliation proof may release position inventory only.
  // It cannot release owner cash, authorize a cancel or revive a session.
  bool confirm(Ticket t,Risk::Finality proof) {
    return owns(t) && positions_->confirm(gateway_.binding().scope,t.segment,t.order,proof);
  }
  Step correct(Ticket t,Text execution,const execution::ExecutionCorrectionV2& c,U now) {
    if (!owns(t)) return Step::Refused;
    const auto* original=gateway_.execution(execution);
    if (!original || original->order!=t.order || original->event!=c.target.execution_id ||
        original->event!=c.target_source_event_id) return Step::Refused;
    const auto step=owner_->correct({t.segment,t.order},c,now);
    if (step==Step::Corrected &&
        (!positions_->correct(gateway_.binding().scope,t.segment,t.order,c) ||
         !gateway_.revise(t,execution,c.replacement ? c.replacement->quantity_lots : 0))) {
      gateway_.fail();
      return Step::Isolated;
    }
    if (step==Step::Isolated) gateway_.fail();
    return step;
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
  bool activate(const Permit& p) {
    if (p.segment!=segment_ || !gateway_.instrument_ready() || !gateway_.supports(offset_) ||
        event_count_>UINT64_MAX-p.first_event ||
        (segment_gate_ && !segment_gate_->available(p.first_event,event_count_)) ||
        !gateway_.activate(p)) return false;
    if (segment_gate_) segment_gate_->issued.push_back({p.first_event,p.first_event+event_count_});
    return true;
  }
  SessionEvent admin(U connection,Text bytes) requires requires(Protocol& p) { p.admin(bytes); } {
    return gateway_.admin(connection,bytes);
  }
  bool subscribe() override { return gateway_.subscribe(); }
  bool unsubscribe() override { return gateway_.unsubscribe(); }
  const Quote* latest() const override { return gateway_.latest(); }
  bool query(Request r) override { return gateway_.query(r); }
  std::optional<std::span<const Row>> rows(Request r) const override { return gateway_.rows(r); }
  template<class T> bool page(Page p,const T* row) {
    const auto ok=gateway_.page(p,row);
    check_account();
    return ok;
  }
  bool end(Page p) {
    const auto ok=gateway_.end(p);
    check_account();
    return ok;
  }

  Step depth(Clock c,const typename Protocol::Depth& depth,U evaluated,U now,Ticket& t) {
    t={};
    if (!current(now) || stage()!=Stage::Ready || !gateway_.instrument_ready() || !gateway_.depth(c,depth)) return Step::Refused;
    Owner::Handle h{};
    const auto& scope=gateway_.binding().scope;
    const bool restrict=stopped() || lots_>unreserved_ || !gateway_.supports(offset_) ||
        !positions_->can_reserve(scope,side_,offset_,lots_);
    // Consume the quote sequence even when there is no room to admit.
    const auto step=owner_->quote(index_,*gateway_.latest(),evaluated,now,h,nullptr,restrict);
    if (step==Step::Reserved) {
      const auto ticket=gateway_.identify(h.order);
      if (h.segment!=segment_ || restrict ||
          !positions_->reserve(scope,h.segment,h.order,side_,offset_,lots_,ticket.issuer)) {
        gateway_.fail();
        return Step::Isolated;
      }
      unreserved_-=lots_;
      t=ticket;
    }
    return step;
  }
  Step submit(Ticket t,Id reference,U now) {
    if (!current(now) || stage()!=Stage::Ready || !gateway_.instrument_ready() || !reference ||
        !owns(t) || stopped() || positions_->frozen() || !gateway_.supports(offset_) ||
        reference.view().size()>50 || (shared_ids_ && !shared_ids_->claim(reference,t.order,1))) return Step::Refused;
    Fact command{};
    const auto step=owner_->submit({t.segment,t.order},now,command);
    if (step!=Step::Submitted) return step;
    if (gateway_.submit_reserved({t,command,reference,offset_})) return step;
    // The original reservation may already be outstanding. Never issue
    // a replacement or release it in response to an encoding failure.
    disconnect();
    return Step::Isolated;
  }
  Step cancel(Ticket t,U id,U now) {
    if (!owns(t)) return Step::Refused;
    Fact command{};
    const auto step=owner_->cancel({t.segment,t.order},id,now,command);
    if (step!=Step::CancelRequested) return step;
    if (gateway_.cancel({t,command})) return step;
    disconnect();
    return Step::Isolated;
  }
  Outcome order(U connection,const typename Protocol::NativeOrder& r,U now) {
    now_=now;
    const auto outcome=gateway_.order(connection,r);
    check_account();
    return outcome;
  }
  Outcome trade(U connection,const typename Protocol::NativeTrade& r,U now) {
    now_=now;
    const auto outcome=gateway_.trade(connection,r);
    check_account();
    return outcome;
  }
};
}

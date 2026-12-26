#pragma once
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <gtrader/execution_projection/offline_gateway_v1.hpp>
#include <gtrader/execution_projection/counter_evidence_v1.hpp>

namespace gtrader::execution_projection::counter {

// One optional, ordered evidence stream per owner. A lost observation
// blocks new reservations, never the processing of already issued work.
class CounterCaptureV1 final {
  std::shared_ptr<ICounterEvidenceV1> sink_;
  bool lost_{};
public:
  U day{};
  explicit CounterCaptureV1(std::shared_ptr<ICounterEvidenceV1> sink,U initial_day)
      :sink_(std::move(sink)),day(initial_day) {}
  bool lost() const { return lost_; }
  void append(const ContinuousTradingV1& owner,const CounterPositionRiskV1& risk,
              CounterEventV1& e,U now) noexcept {
    const auto& s=e.scope;
    const auto a=owner.exposure(s.account_id);
    const auto pos=owner.position(s.account_id,s.venue_id,s.instrument_id);
    e.day=day;
    e.published=owner.published(e.segment);
    if (!a || !pos || !e.published || !sink_->append(e,
        {a->held,a->filled,a->commission,a->used_margin,a->frozen_margin,a->frozen_fees,
         a->available,*pos,risk.position(Direction::Long),risk.position(Direction::Short)},now))
      lost_=true;
  }
  void bind(const ContinuousTradingV1& owner,const CounterPositionRiskV1& risk,
            const MemoryBusinessGroupV1::Replay::Funding& f,CounterPositionRiskV1::Initial initial,
            U index,U segment,Vendor vendor,const BusinessPartitionV1& partition,U now) {
    CounterEventV1 e{};
    e.action=CounterActionV1::Bind;
    e.vendor=vendor;
    e.route=index;
    e.scope=partition.scope;
    e.producer=partition.correction_producer;
    e.epoch=partition.correction_epoch;
    e.segment=segment;
    e.initial=initial;
    e.opening=f.opening_balance;
    e.margin=f.margin_per_lot;
    e.fee=f.fee_per_lot;
    append(owner,risk,e,now);
  }
};

// When several strategies share a native session they also share its ID
// namespaces. A per-adapter check alone cannot reject a sibling collision.
class CounterSessionIdsV1 final {
  runtime::FixedIndexV1<11> ids_;
  static auto key_for(const Id& id,U kind,char server=0) {
    std::array<U,11> key{};
    const auto bytes=id.view();
    std::memcpy(key.data(),bytes.data(),bytes.size());
    key.back()=kind*256+static_cast<unsigned char>(server);
    return key;
  }
  bool claim(const Id& id,U order,U kind,char server=0) {
    if (!id) return false;
    const auto key=key_for(id,kind,server);
    if (auto prior=ids_.find(key)) return *prior==order;
    return ids_.insert(key,order);
  }
public:
  explicit CounterSessionIdsV1(std::size_t n):ids_(n) {}
  bool available(const Id& ref) const {
    return ids_.size()<ids_.capacity() && !ids_.find(key_for(ref,1));
  }
  bool submitted(const Id& ref,U order) {
    return ids_.insert(key_for(ref,1),order);
  }
  bool report(const Report& r) {
    return (!r.system || claim(r.system,r.ticket.order,2,r.server)) &&
           (!r.execution || claim(r.execution,r.ticket.order,3));
  }
};

// A new internal segment does not establish that a native client or
// front/session pair has changed. Retain its numeric high-water mark
// across every attached strategy and segment. No allocation on activation.
class CounterNativeNumbersV1 final {
  runtime::FixedIndexV1<4> sessions_;
  std::vector<U> last_;
public:
  explicit CounterNativeNumbersV1(std::size_t capacity):sessions_(capacity),last_(capacity) {}
  U* bind(const std::array<U,4>& session,U observed) {
    auto slot=sessions_.find(session);
    if (!slot) {
      slot=sessions_.size();
      if (!sessions_.insert(session,*slot)) return nullptr;
    }
    auto& last=last_[*slot];
    last=std::max(last,observed);
    return &last;
  }
};

// Cold registration assigns disjoint report ranges. The retired adapter
// keeps its own ticket issuer for late reports and permitted cancels.
struct CounterSegmentV1 {
  struct Range { U first,end; };
  std::vector<Range> issued;
  bool active{},bound{};
  U until{};
  bool current(U now) const { return active && (!until || now<until); }
  bool available(U first,U count) const {
    return first && count<=UINT64_MAX-first &&
      std::ranges::none_of(issued,[&](const Range& r){
        return first<r.end && r.first<first+count;
      });
  }
};

// Only the owner may touch preallocated storage between events. The
// hint takes no quote, command or sequence number and grants no rights.
class CounterRouteEndpointV1:public IQueryGateway {
  friend class CounterRoutesV1;
  virtual void warm_next() noexcept=0;
};

// One bound SDK adapter on a single-owner event loop.
// No public method accepts a fabricated outbound Fact. Only the owner
// creates reservations, order identities, cancel requests and reports.
template<class Protocol>
class ContinuousCounterV1 final:private IReportSink,public IMarketDataGateway,public CounterRouteEndpointV1 {
  using Owner=ContinuousTradingV1;
  using Step=BusinessStepV1;
  friend class CounterRoutesV1;
  std::shared_ptr<Owner> owner_;
  CounterSegmentV1* segment_gate_{};
  CounterSessionIdsV1* shared_ids_{};
  CounterNativeNumbersV1* numbers_{};
  U* last_number_{};
  unsigned char* account_stop_{};
  bool owns(Ticket t) const {
    return gateway_.owns(t) && positions_->owns(gateway_.binding().scope,t);
  }
  using Action=CounterActionV1;
  using Origin=CounterOriginV1;
  std::shared_ptr<CounterCaptureV1> capture_;
  bool bound() const { return !segment_gate_ || segment_gate_->bound; }
  bool stopped() const { return (account_stop_ && *account_stop_) || (capture_ && capture_->lost()); }
  CounterEventV1 event(Action a,U order=0,Origin origin=Origin::Owner) const {
    CounterEventV1 e{};
    e.scope=gateway_.binding().scope;
    e.vendor=Protocol::vendor;
    e.segment=segment_;
    e.route=index_;
    e.connection=gateway_.connection_;
    e.order=order;
    e.action=a;
    e.origin=origin;
    e.side=side_;
    e.offset=offset_;
    return e;
  }
  void emit(CounterEventV1& e,U now) const {
    if (bound()) capture_->append(*owner_,*positions_,e,now);
  }
  void notice(const Order& r) override {
    if (!capture_) return;
    auto e=event(Action::OrderNotice,0,Origin::Push);
    e.reference=r.reference; e.system=r.system; e.execution=r.report_id; e.server=r.server;
    e.side=r.side; e.offset=r.offset; e.state=U(r.state); e.cancel=r.cancel_id;
    e.lots=r.lots; e.cumulative=r.filled; e.ticks=r.limit_ticks;
    e.front=r.front; e.session=r.session;
    e.native_state=r.native_state; e.native_submit=r.native_submit;
    emit(e,now_);
  }
  void notice(const Trade& r) override {
    if (!capture_) return;
    auto e=event(Action::TradeNotice,0,Origin::Push);
    e.reference=r.reference; e.system=r.system; e.execution=r.execution; e.server=r.server;
    e.side=r.side; e.offset=r.offset; e.lots=r.lots; e.ticks=r.price_ticks;
    if (r.terms) e.cumulative=r.terms->cumulative;
    emit(e,now_);
  }
  void query_evidence(Page page,bool ok,bool row) {
    if (!capture_ || !bound() || page.request.kind==Query::Instrument) return;
    auto e=event(Action::QueryEvidence,0,Origin::Query);
    e.state=U(page.request.kind); e.request=page.request.id;
    // Request completion is independent of both data presence and truth.
    e.sequence=ok ? gateway_.rows_.size() : 0;
    e.event=ok ? (page.last ? 2 : 1) : 0;
    if (!ok) e.ticks=page.error;
    if (ok && row && !gateway_.rows_.empty()) {
      const auto& r=gateway_.rows_.back();
      if (auto o=std::get_if<Order>(&r)) {
        e.reference=o->reference; e.system=o->system; e.server=o->server; e.target=U(o->state);
        e.side=o->side; e.offset=o->offset; e.lots=o->lots; e.cumulative=o->filled;
        e.ticks=o->limit_ticks; e.cancel=o->cancel_id;
        e.front=o->front; e.session=o->session;
        e.native_state=o->native_state; e.native_submit=o->native_submit;
      } else if (auto t=std::get_if<Trade>(&r)) {
        e.reference=t->reference; e.system=t->system; e.execution=t->execution; e.server=t->server;
        e.side=t->side; e.offset=t->offset; e.lots=t->lots; e.ticks=t->price_ticks;
      } else if (auto f=std::get_if<Funds>(&r)) {
        e.reference=f->currency;
        if (f->available) { e.target=1; e.ticks=*f->available; }
      } else if (auto p=std::get_if<Position>(&r)) {
        e.reference=p->detail; e.target=1+U(p->direction); e.lots=p->lots;
        if (p->today) { e.revision=1; e.cumulative=*p->today; }
      }
    }
    emit(e,0);
  }
  bool reported_isolation_{};
  void check_account() {
    if (capture_ && bound() && stage()==Stage::Frozen && !reported_isolation_) {
      reported_isolation_=true;
      auto e=event(Action::Isolated);
      emit(e,0);
    }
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
  void warm_next() noexcept override {
    gateway_.warm_next();
    positions_->warm_next();
  }
  ContinuousCounterV1(std::shared_ptr<Owner> owner,Binding binding,U segment,
                      std::size_t orders,std::size_t rows,std::size_t fills,U lots,
                      Side side,Offset offset,std::shared_ptr<Risk> risk,std::size_t corrections)
      :owner_(std::move(owner)),gateway_(std::move(binding),*this,orders,rows,fills+corrections,16,corrections),
       positions_(std::move(risk)),segment_(segment),lots_(lots),unreserved_(fills),
       side_(side),offset_(offset) {
    event_count_=orders*2+fills+corrections;
  }
  bool apply(const Report& r) override {
    if (!owns(r.ticket) || r.offset!=offset_ || !positions_->apply_report(r,true) ||
        (shared_ids_ && !shared_ids_->report(r)) ||
        owner_->report({r.ticket.segment,r.ticket.order},r.scope,r.fact,now_)!=Step::Reported ||
        !positions_->apply(r)) return false;
    if (capture_) {
      using Kind=MemoryRouteKindV1;
      const auto& f=r.fact;
      const auto action=f.kind==Kind::Accepted ? Action::Accepted :
          f.kind==Kind::Rejected ? Action::Rejected :
          f.kind==Kind::Fill ? Action::Fill : Action::Cancelled;
      auto e=event(action,r.ticket.order,Origin::Push);
      e.reference=r.reference; e.system=r.system; e.server=r.server; e.execution=r.execution;
      e.event=f.event_id; e.sequence=f.source_sequence; e.cancel=f.cancel_request_id;
      e.lots=f.lots; e.ticks=f.price_ticks;
      emit(e,now_);
    }
    return true;
  }
public:
  static std::unique_ptr<ContinuousCounterV1> start(
      Binding binding,BusinessGroupConfigV1 config,Owner::Permit permit,Owner::Limits limits,
      const MemoryBusinessGroupV1::Replay::Funding& funding,const std::filesystem::path& archive,
      std::size_t query_rows,std::size_t fill_budget=0,
      Offset offset=Offset::Open,Risk::Initial initial={},
      std::shared_ptr<ICounterEvidenceV1> evidence={}) {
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
    auto owner=Owner::start(config,permit,limits,{&funding,1},archive);
    if (!owner) return {};
    auto result=std::unique_ptr<ContinuousCounterV1>(new ContinuousCounterV1(
        std::move(owner),std::move(binding),permit.scope.generation,capacity,query_rows,fills,lots,side,offset,std::move(risk),corrections));
    if (evidence) {
      result->capture_=std::make_shared<CounterCaptureV1>(std::move(evidence),permit.day);
      result->capture_->bind(result->owner(),result->positions(),funding,initial,0,
          permit.scope.generation,Protocol::vendor,p,permit.valid_from_ns);
      if (result->capture_->lost()) return {};
    }
    return result;
  }

  const Risk& positions() const { return *positions_; }
  // Independent reconciliation proof may release position inventory only.
  // It cannot release owner cash, authorize a cancel or revive a session.
  bool confirm(Ticket t,Risk::Finality proof) {
    if (!owns(t) || (capture_ && capture_->lost()) ||
        !positions_->confirm(gateway_.binding().scope,t.segment,t.order,proof)) return false;
    if (capture_) {
      auto e=event(Action::Final,t.order);
      e.finality=proof;
      emit(e,0);
    }
    return true;
  }
  Step correct(Ticket t,Text execution,const execution::ExecutionCorrectionV2& c,U now) {
    if (!owns(t)) return Step::Refused;
    const auto* original=gateway_.execution(execution);
    if (!original || original->order!=t.order || original->event!=c.target.execution_id ||
        original->event!=c.target_source_event_id) return Step::Refused;
    if (!positions_->adjust(gateway_.binding().scope,t.segment,t.order,c,true)) {
      if (!positions_->frozen()) return Step::Refused;
      gateway_.fail();
      check_account();
      return Step::Isolated;
    }
    const auto step=owner_->correct({t.segment,t.order},c,now);
    if (step==Step::Corrected &&
        (!positions_->correct(gateway_.binding().scope,t.segment,t.order,c) ||
         !gateway_.revise(t,execution,c.replacement ? c.replacement->quantity_lots : 0))) {
      gateway_.fail();
      check_account();
      return Step::Isolated;
    }
    if (capture_ && step==Step::Corrected) {
      auto e=event(Action::Correct,t.order,Origin::Push);
      e.execution=Id(execution);
      e.target=c.target_source_event_id; e.event=c.source_event_id; e.sequence=c.producer_sequence;
      e.correction=c.correction_id; e.revision=c.revision; e.predecessor=c.predecessor_revision;
      e.producer=c.producer_id; e.epoch=c.source_epoch;
      if (c.replacement) { e.lots=c.replacement->quantity_lots; e.ticks=c.replacement->price_ticks; }
      emit(e,now);
    }
    if (step==Step::Isolated) { gateway_.fail(); check_account(); }
    return step;
  }
  const Owner& owner() const { return *owner_; }
  const Protocol& protocol() const { return gateway_.protocol(); }
  Restriction restriction() const { return gateway_.restriction(); }
  Outcome action_error(const NativeActionError& failure) {
    const auto result=gateway_.action_error(failure);
    if (capture_ && result!=Outcome::Frozen) {
      auto e=event(Action::Failure,0,Origin::Push);
      e.reference=failure.reference; e.ticks=failure.error;
      e.request=failure.native_id; e.event=failure.request_id; e.state=U(failure.kind);
      emit(e,0);
    }
    check_account();
    return result;
  }
  std::optional<NativeActionError> action_failure(Ticket t,bool cancel) const {
    return gateway_.action_failure(t,cancel);
  }
  Stage stage() const { return gateway_.stage(); }
  bool connect(U connection) { return gateway_.connect(connection); }
  void disconnect() {
    if (capture_ && gateway_.issuer_) {
      auto e=event(Action::Disconnected);
      emit(e,0);
    }
    gateway_.disconnect();
  }
  bool login(U connection,const typename Protocol::Login& l) { return gateway_.login(connection,l); }
  bool activate(const Permit& p) {
    if (p.segment!=segment_ || !gateway_.instrument_ready() || !gateway_.supports(offset_) ||
        event_count_>UINT64_MAX-p.first_event ||
        (segment_gate_ && !segment_gate_->available(p.first_event,event_count_)) ||
        !gateway_.activate(p)) return false;
    if constexpr (requires { protocol().number_scope(p.scope.account_id); }) {
      if (numbers_) {
        last_number_=numbers_->bind(protocol().number_scope(p.scope.account_id),protocol().last_number());
        if (!last_number_) return gateway_.fail();
      }
    }
    if (segment_gate_) segment_gate_->issued.push_back({p.first_event,p.first_event+event_count_});
    return true;
  }
  SessionEvent admin(U connection,Text bytes) requires requires(Protocol& p) { p.admin(bytes); } {
    const auto outcome=gateway_.admin(connection,bytes);
    if (capture_ && outcome==SessionEvent::Logout) {
      auto e=event(Action::Disconnected);
      emit(e,0);
    }
    check_account();
    return outcome;
  }
  bool subscribe() override { return gateway_.subscribe(); }
  bool unsubscribe() override { return gateway_.unsubscribe(); }
  const Quote* latest() const override { return gateway_.latest(); }
  bool query(Request r) override {
    return (bound() || r.kind==Query::Instrument) && gateway_.query(r);
  }
  std::optional<std::span<const Row>> rows(Request r) const override { return gateway_.rows(r); }
  template<class T> bool page(Page p,const T* row) {
    const auto ok=gateway_.page(p,row);
    query_evidence(p,ok,row!=nullptr);
    check_account();
    return ok;
  }
  bool end(Page p) {
    const auto ok=gateway_.end(p);
    query_evidence(p,ok,false);
    check_account();
    return ok;
  }

  Step depth(Clock c,const typename Protocol::Depth& depth,U evaluated,U now,Ticket& t) {
    t={};
    if (!current(now) || stage()!=Stage::Ready || !gateway_.instrument_ready()) return Step::Refused;
    if (!gateway_.depth(c,depth)) { check_account(); return Step::Refused; }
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
        check_account();
        return Step::Isolated;
      }
      unreserved_-=lots_;
      t=ticket;
      if (capture_) {
        auto e=event(Action::Reserve,t.order);
        e.lots=lots_;
        emit(e,now);
      }
    }
    return step;
  }
  Step submit(Ticket t,Id reference,U now) {
    if (!current(now) || stage()!=Stage::Ready || !gateway_.instrument_ready() || !reference ||
        !owns(t) || stopped() || positions_->frozen() || !gateway_.supports(offset_) ||
        reference.view().size()>50) return Step::Refused;
    // A replay never binds another client reference or consumes a slot
    // reserved for a later acknowledgement or trade.
    const bool prior=gateway_.submitted(t);
    U number=0;
    if (!prior) {
      if constexpr (requires { gateway_.protocol_.candidate_number(reference); }) {
        number=gateway_.protocol_.candidate_number(reference);
        if (!number || (last_number_ && number<=*last_number_)) return Step::Refused;
      }
      if constexpr (requires { Protocol::valid_reference(reference); }) {
        if (!Protocol::valid_reference(reference)) return Step::Refused;
      }
      if (shared_ids_ ? !shared_ids_->available(reference) : !gateway_.unused(reference))
        return Step::Refused;
    }
    Fact command{};
    const auto step=owner_->submit({t.segment,t.order},now,command);
    if (step!=Step::Submitted) return step;
    if (capture_) {
      auto e=event(Action::Submit,t.order);
      e.reference=reference; e.event=command.event_id;
      e.lots=command.lots; e.ticks=command.plan.limit_price_ticks;
      emit(e,now);
    }
    if (!prior && last_number_) *last_number_=number;
    if (!prior && (!shared_ids_ || shared_ids_->submitted(reference,t.order)) &&
        gateway_.submit_reserved({t,command,reference,offset_})) return step;
    // The original reservation may already be outstanding. Never issue
    // a replacement or release it in response to an encoding failure.
    gateway_.fail();
    check_account();
    disconnect();
    return Step::Isolated;
  }
  Step cancel(Ticket t,U id,U now) {
    if (!owns(t) || !gateway_.can_cancel(t,id)) return Step::Refused;
    Fact command{};
    const auto step=owner_->cancel({t.segment,t.order},id,now,command);
    if (step!=Step::CancelRequested) return step;
    if (capture_) {
      auto e=event(Action::Cancel,t.order);
      e.cancel=id; e.event=command.event_id;
      emit(e,now);
    }
    if (gateway_.cancel({t,command})) return step;
    gateway_.fail();
    check_account();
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

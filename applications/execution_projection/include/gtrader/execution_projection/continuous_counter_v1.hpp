#pragma once
#include <chrono>
#include <map>
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <gtrader/execution_projection/offline_gateway_v1.hpp>
#include <gtrader/execution_projection/counter_evidence_v1.hpp>
#include <gtrader/execution_projection/tap_trader_mode_v1.hpp>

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
  void warm_next() const noexcept { sink_->warm_next(); }
  bool lost() const { return lost_ || sink_->failed(); }
  bool writable() const { return !lost_ && sink_->writable(); }
  bool can_admit(bool replay=false) const {
    return !lost_ && (replay ? sink_->writable() : sink_->can_admit());
  }
  bool can_checkpoint(U n) const { return writable() && sink_->can_checkpoint(n); }
  // Non-final rows attest to a receipt or mark, never an intermediate wallet.
  void stage(const CounterEventV1& e) noexcept {
    if (!sink_->append(e,{},0)) lost_=true;
  }
  bool append(const ContinuousTradingV1& owner,const CounterPositionRiskV1& risk,
              CounterEventV1& e,U now,U amendment_tip=0) noexcept {
    const auto& s=e.scope;
    const auto a=owner.exposure(s.account_id);
    const auto pos=owner.position(s.account_id,s.venue_id,s.instrument_id);
    e.day=day;
    e.published=owner.published(e.segment);
    if (amendment_tip) {
      if (e.action!=CounterActionV1::Amend || !e.published || amendment_tip!=e.published+1) {
        lost_=true;
        return false;
      }
      e.published=amendment_tip;
    }
    const bool accepted=a && pos && e.published && sink_->append(e,
        {a->held,a->filled,a->commission,a->used_margin,a->frozen_margin,a->frozen_fees,
         a->available,*pos,risk.position(Direction::Long),risk.position(Direction::Short)},now);
    if (!accepted) lost_=true;
    return accepted;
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
  template<class> friend class ContinuousCounterV1;
  using ReferenceKey=runtime::FixedIndexV1<7>::Key;
  // Interleaved fills must not break the dense decimal client-ID run.
  // This storage is split out of the original session budget.
  runtime::FixedIndexV1<7> references_;
  runtime::FixedIndexV1<11> ids_;
  runtime::FixedIndexV1<1> cancels_;
  std::unique_ptr<runtime::FixedIndexV1<11>> changes_,statuses_;
  const std::size_t change_ids_;
  static auto action(U id) { return std::array<U,11>{id,0,0,0,0,0,0,0,0,0,1024}; }
  static auto key_for(const Id& id,U kind,char server=0) {
    std::array<U,11> key{};
    const auto bytes=id.view();
    std::memcpy(key.data(),bytes.data(),bytes.size());
    key.back()=kind*256+static_cast<unsigned char>(server);
    return key;
  }
  bool available(const Id& ref,ReferenceKey& id) const {
    const auto text=ref.view();
    if (text.empty() || text.size()>50) return false;
    id=offline::native_id_key<7>(text);
    return available_key(ref,id);
  }
  bool available_key(const Id& ref,const ReferenceKey& id) const {
    return !references_.find(id) && (!changes_ || !changes_->find(key_for(ref,1)));
  }
  bool submit_key(const ReferenceKey& id,U order) { return references_.insert(id,order); }
  bool claim(const Id& id,U order,U kind,char server=0) {
    if (!id) return false;
    const auto key=key_for(id,kind,server);
    if (auto prior=ids_.find(key)) return *prior==order;
    return ids_.insert(key,order);
  }
public:
  explicit CounterSessionIdsV1(std::size_t n,bool fix=false,CounterHistoryBudgetV1 history={},
                               std::size_t orders=0)
      :references_(orders>n/2 ? throw std::length_error("shared order IDs") : orders ? orders : n/2),
       ids_(n-references_.capacity()),cancels_(references_.capacity()),
       change_ids_(history.amendments>runtime::FixedIndexV1<11>::max_capacity()/3 ?
                   throw std::length_error("shared amendment IDs") :
                   history.amendments ? history.amendments*3 : n*6) {
    if (fix) statuses_=std::make_unique<runtime::FixedIndexV1<11>>(
        history.fix_statuses ? history.fix_statuses : n*4);
  }
  bool status(const Id& id,U order) {
    if (!statuses_ || !id) return true;
    const auto key=key_for(id,3);
    if (ids_.find(key)) return false;
    if (auto prior=statuses_->find(key)) return *prior==order;
    return statuses_->insert(key,order);
  }
  bool new_system(const Id& id,U order) {
    const auto key=key_for(id,2);
    if (!changes_ || ids_.find(key)) return false;
    if (auto prior=changes_->find(key)) return *prior==order;
    return changes_->insert(key,order);
  }
  bool cancelled(U id) const { return cancels_.find({id}).has_value(); }
  bool cancelling(U id,U order) {
    return !used(id) && cancels_.insert({id},order);
  }
  void warm_next() noexcept { references_.warm_next(); }
  bool available(const Id& ref) const {
    // Renaming an existing order consumes a change row, never another
    // submission slot. This check concerns uniqueness only.
    ReferenceKey id;
    return available(ref,id);
  }
  bool enable_changes() try {
    // Request, new client reference and CQG version-specific system ID.
    if (!changes_) changes_=std::make_unique<runtime::FixedIndexV1<11>>(change_ids_);
    return true;
  } catch (const std::bad_alloc&) { return false; }
  bool used(U id) const { return changes_ && changes_->find(action(id)).has_value(); }
  bool changed(const Amend& a,bool rename) {
    return changes_ && changes_->insert(action(a.id),a.ticket.order) &&
        (!rename || changes_->insert(key_for(a.reference,1),a.ticket.order));
  }
  bool submitted(const Id& ref,U order) {
    return submit_key(offline::native_id_key<7>(ref.view()),order);
  }
  bool report(const Report& r) {
    return (!r.system || ((!changes_ || !changes_->find(key_for(r.system,2,r.server))) &&
            claim(r.system,r.ticket.order,2,r.server))) &&
           (!r.execution || ((!statuses_ || !statuses_->find(key_for(r.execution,3))) &&
            claim(r.execution,r.ticket.order,3)));
  }
};

// A new internal segment does not establish that a native client or
// front/session pair has changed. Retain its numeric high-water mark
// across every attached strategy and segment. Growth is confined to cold
// activation after exhausting the initial namespace reserve. Map nodes keep
// every pointer stable, including on a return to a prior native session.
class CounterNativeNumbersV1 final {
  runtime::FixedIndexV1<4> sessions_;
  std::vector<U> last_;
  std::map<std::array<U,4>,U> extra_;
public:
  explicit CounterNativeNumbersV1(std::size_t capacity):sessions_(capacity),last_(capacity) {}
  U* bind(const std::array<U,4>& session,U observed) {
    auto slot=sessions_.find(session);
    if (!slot) {
      if (sessions_.size()==last_.size()) {
        if (runtime::HotPathIoScopeV1::active()) return nullptr;
        try {
          auto& last=extra_[session];
          last=std::max(last,observed);
          return &last;
        } catch (const std::bad_alloc&) { return nullptr; }
      }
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
class CounterRouteEndpointV1:public IQueryGateway,public IAmendGateway {
  friend class CounterRoutesV1;
  virtual void warm_next() noexcept=0;
  virtual bool settled_route() const noexcept=0;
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
  bool stopped(bool replay=false) const {
    return (account_stop_ && *account_stop_) || (capture_ && !capture_->can_admit(replay));
  }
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
    e.offset=native_offset(order);
    return e;
  }
  bool emit(CounterEventV1& e,U now,U amendment_tip=0) const {
    return !capture_ || (bound() && capture_->append(*owner_,*positions_,e,now,amendment_tip));
  }
  bool status_id(const Id& id,U order) override {
    return !shared_ids_ || shared_ids_->status(id,order);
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
  using Trader=TapTraderModeV1;
  std::shared_ptr<const Trader> trader_;
  char* product_mode_{}; // Shared by all delivery months within this segment.
  Offset native_offset(U order) const {
    if constexpr (Protocol::vendor==Vendor::Tap) {
      if (order && trader_) {
        const auto* o=positions_->lookup(gateway_.binding().scope,segment_,order);
        return o ? o->offset : Offset::Unknown;
      }
    }
    return offset_;
  }
  bool revised(Ticket ticket) const {
    if constexpr (Protocol::vendor==Vendor::Tap)
      return positions_->ledger_->conversion==ticket && positions_->ledger_->revised;
    return false;
  }
  bool settled_route() const noexcept override {
    return stage()==Stage::Ready && positions_->ledger_->conversion.segment!=segment_ &&
        !gateway_.querying_ && gateway_.early_.empty() &&
        (!gateway_.amendments_ || !gateway_.amendments_->outstanding());
  }
  void warm_next() noexcept override {
    gateway_.warm_next();
    positions_->warm_next();
    if (shared_ids_) shared_ids_->warm_next();
  }
  ContinuousCounterV1(std::shared_ptr<Owner> owner,Binding binding,U segment,
                      std::size_t orders,std::size_t rows,std::size_t fills,U lots,
                      Side side,Offset offset,std::shared_ptr<Risk> risk,std::size_t corrections,
                      CounterHistoryBudgetV1 history,std::shared_ptr<const Trader> trader)
      :owner_(std::move(owner)),gateway_(std::move(binding),*this,orders,rows,fills+corrections,16,corrections,history),
       positions_(std::move(risk)),segment_(segment),lots_(lots),unreserved_(fills),
       side_(side),offset_(offset),trader_(std::move(trader)) {
    event_count_=orders*2+fills+corrections;
  }
  void prepare_amendments(std::size_t count) {
    gateway_.spare_amendments_=std::make_unique<CounterAmendBookV1>(count,gateway_.history_.amendments);
  }
  bool apply(const Report& r) override {
    if (!owns(r.ticket) || !positions_->apply_report(r,true) ||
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
      std::shared_ptr<ICounterEvidenceV1> evidence={},CounterHistoryBudgetV1 history={},
      std::shared_ptr<const Trader> trader={}) {
    if (trader && !trader->matches(binding)) return {};
    if (!binding.valid() || binding.vendor!=Protocol::vendor || config.partitions.size()!=1 ||
        !query_rows || query_rows>std::vector<Row>{}.max_size() ||
        permit.scope!=config.group || permit.day!=binding.scope.trading_day) return {};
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
    if (!capabilities(binding.vendor).supports(offset) || !Risk::compatible(initial.close_rule,offset) ||
        p.correction_capacity>(SIZE_MAX-fills)/capacity/2) return {};
    const auto corrections=capacity*p.correction_capacity;
    if (!history.resolve(binding.vendor,capacity,fills+corrections)) return {};
    auto risk=std::make_shared<Risk>(binding,initial,capacity,fills+2*corrections);
    if (risk->frozen()) return {};
    auto owner=Owner::start(config,permit,limits,{&funding,1},archive);
    if (!owner) return {};
    auto result=std::unique_ptr<ContinuousCounterV1>(new ContinuousCounterV1(
        std::move(owner),std::move(binding),permit.scope.generation,capacity,query_rows,fills,lots,side,offset,std::move(risk),corrections,history,std::move(trader)));
    if (evidence) {
      result->capture_=std::make_shared<CounterCaptureV1>(std::move(evidence),permit.day);
      result->capture_->bind(result->owner(),result->positions(),funding,initial,0,
          permit.scope.generation,Protocol::vendor,p,permit.valid_from_ns);
      if (result->capture_->lost()) return {};
    }
    return result;
  }

  const Risk& positions() const { return *positions_; }
  CounterHistoryBudgetV1 remaining_history() const noexcept {
    const auto* book=gateway_.amendments_.get();
    return {book ? book->remaining() : 0,gateway_.executions_.status_room()};
  }
  // A controller attests the actual last accepted native terms at the
  // independent cutoff. This is an input from reconciliation, not a query
  // synthesized from the current local view.
  struct TerminalProof {
    Scope scope;
    U segment{},order{},connection{};
    Id reference,system;
    char server{};
    U revision{},lots{};
    Amount limit_ticks{};
    Risk::Finality finality;
    Id native_system{};
  };
  // Position-only confirmation cannot retire a cash reservation.
  bool confirm(Ticket t,Risk::Finality proof) {
    return reconcile(t,proof,nullptr);
  }
  bool confirm_terminal(Ticket t,const TerminalProof& proof) {
    return reconcile(t,proof.finality,&proof);
  }
private:
  bool reconcile(Ticket t,Risk::Finality proof,const TerminalProof* strict) {
    const auto slot=gateway_.tickets_.find({t.order});
    if (!owns(t) || !slot || gateway_.pending(*slot) || gateway_.applying_) return false;
    const auto& scope=gateway_.binding().scope;
    auto* o=positions_->lookup(scope,t.segment,t.order);
    const auto& live=gateway_.slots_[*slot];
    if (!o || live.deferred || live.request.ticket!=t) return false;
    if (strict) {
      const auto& p=*strict;
      const auto* book=gateway_.amendments_.get();
      if (p.scope!=scope || p.segment!=t.segment || p.order!=t.order ||
          p.connection!=gateway_.connection_ || p.reference!=live.reference() ||
          p.system!=live.accepted.system || p.server!=live.accepted.server ||
          p.native_system!=live.accepted.native_system ||
          p.revision!=(book ? book->revision(*slot) : 1) || p.lots!=live.lots() ||
          p.limit_ticks!=live.limit() || proof.filled!=live.matched() ||
          (!o->terminal && o->lots-o->filled>UINT64_MAX-positions_->terminal_lots_)) return false;
    }
    const bool repeated_terminal=strict && o->terminal && o->proof==proof;
    if (capture_ && !capture_->can_admit(repeated_terminal)) return false;
    // A net release can remove both a frozen close and a pending open.
    // Restore the complete position view if Final cannot be retained.
    auto& inventory=positions_->ledger_->book;
    const auto before=inventory;
    const auto previous=o->proof;
    const auto released=o->released;
    const bool was_full=o->was_full;
    if (!positions_->confirm(scope,t.segment,t.order,proof)) return false;
    // Ordinary reconciliation records every observation, even repeats.
    if (repeated_terminal) return true;
    if (capture_) {
      auto e=event(Action::Final,t.order);
      e.finality=proof;
      if (strict) {
        e.state=1;
        e.reference=strict->reference;
        e.system=strict->system;
        e.server=strict->server;
        e.execution=strict->native_system;
        e.revision=strict->revision;
        e.lots=strict->lots;
        e.ticks=strict->limit_ticks;
      }
      if (!emit(e,0)) {
        inventory=before;
        if (!previous.late_window_closed) positions_->track();
        o->proof=previous;
        o->released=released;
        o->was_full=was_full;
        return false;
      }
    }
    positions_->ledger_->release_conversion(t);
    // Publish retirement authority only once the Final row is accepted.
    if (strict && !o->terminal) {
      positions_->terminal_lots_+=o->lots-o->filled;
      o->terminal=true;
    }
    return true;
  }
public:
  Step correct(Ticket t,Text execution,const execution::ExecutionCorrectionV2& c,U now) {
    if (!owns(t)) return Step::Refused;
    const auto* original=gateway_.execution(execution);
    if (!original || original->order!=t.order || original->event!=c.target.execution_id ||
        original->event!=c.target_source_event_id) return Step::Refused;
    const auto n=gateway_.tickets_.find({t.order});
    if (!n) return Step::Refused;
    const auto& slot=gateway_.slots_[*n];
    if (gateway_.amendments_ && c.replacement) {
      const auto& next=*c.replacement;
      const auto limit=original->amendment ?
          gateway_.amendments_->terms(original->amendment).limit_ticks :
          slot.original_command().plan.limit_price_ticks;
      if (!contracts::within_positive_limit_v1(side_,limit,next.price_ticks)) return Step::Refused;
    }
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
        (segment_gate_ && !segment_gate_->available(p.first_event,event_count_))) return false;
    if (product_mode_ && *product_mode_ && *product_mode_!=gateway_.instrument_->native_close_mode) {
      if (account_stop_) *account_stop_=1;
      return false;
    }
    if (!gateway_.activate(p)) return false;
    if (product_mode_) *product_mode_=gateway_.instrument_->native_close_mode;
    if (p.atomic_amend && shared_ids_ && !shared_ids_->enable_changes()) return gateway_.fail();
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

  Trader::Decision tap_preview(Offset intent=Offset::Unknown) const requires (Protocol::vendor==Vendor::Tap) {
    if (!trader_ || !gateway_.instrument_ready() || !gateway_.instrument_ ||
        stage()!=Stage::Ready || positions_->frozen()) return {};
    auto decision=trader_->decide(gateway_.instrument_->native_close_mode,offset_,intent,side_,lots_,*positions_);
    if (decision.reason!=Trader::Reason::Allowed) return decision;
    if (!gateway_.supports(decision.native)) return {Trader::Reason::Unsupported};
    if (!positions_->can_reserve(gateway_.binding().scope,side_,decision.native,lots_))
      return {Trader::Reason::Insufficient};
    return decision;
  }
  Step depth(Clock c,const typename Protocol::Depth& depth,U evaluated,U now,Ticket& t,
             Offset intent=Offset::Unknown) {
    t={};
    if (!current(now) || stage()!=Stage::Ready || !gateway_.instrument_ready()) return Step::Refused;
    if constexpr (requires { Protocol::quote_time_valid(depth,now); }) {
      if (!Protocol::quote_time_valid(depth,now)) {
        gateway_.restrict_new(Restriction::MarketData);
        check_account();
        return Step::Refused;
      }
    }
    if (!gateway_.depth(c,depth)) { check_account(); return Step::Refused; }
    Owner::Handle h{};
    const auto& scope=gateway_.binding().scope;
    Trader::Decision decision{};
    Offset native=offset_;
    if constexpr (Protocol::vendor==Vendor::Tap) {
      if (trader_) {
        decision=tap_preview(intent);
        native=decision.native;
      }
    }
    const bool restrict=stopped() || lots_>unreserved_ ||
        (trader_ ? decision.reason!=Trader::Reason::Allowed :
         intent!=Offset::Unknown || !gateway_.supports(native) ||
         !positions_->can_reserve(scope,side_,native,lots_));
    // Consume the quote sequence even when there is no room to admit.
    const auto step=owner_->quote(index_,*gateway_.latest(),evaluated,now,h,nullptr,restrict);
    if (step==Step::Reserved) {
      const auto ticket=gateway_.identify(h.order);
      if (h.segment!=segment_ || restrict ||
          !positions_->reserve(scope,h.segment,h.order,side_,native,lots_,ticket.issuer)) {
        gateway_.fail();
        check_account();
        return Step::Isolated;
      }
      if constexpr (Protocol::vendor==Vendor::Tap) {
        if (depth.state_evidence) {
          // reserve() appended exactly this order on the owner thread.
          auto& order=positions_->orders_.back();
          order.submit_from=now;
          order.submit_through=gateway_.protocol_.submit_through(*depth.state_evidence);
        }
      }
      unreserved_-=lots_;
      if (trader_ && decision.converted()) positions_->ledger_->conversion=ticket;
      if (capture_) {
        auto e=event(Action::Reserve,ticket.order);
        e.lots=lots_;
        if (trader_) {
          e.reference=trader_->id();
          e.state=U(decision.mode);
          e.target=U(decision.intent);
          e.native_state=gateway_.instrument_->native_close_mode;
        }
        // The owner has a live hold. Keep it for reconciliation without
        // granting a submission ticket for an unrecorded reservation.
        if (!emit(e,now)) return Step::Isolated;
      }
      t=ticket;
    }
    return step;
  }
  // Only local, never transmitted reservations. A repeated withdrawal
  // must not release another hold or generate a second notification.
  Step withdraw_unsent(Ticket t,U now) {
    if (!bound() || !owns(t) || gateway_.submitted(t)) return Step::Refused;
    const auto slot=positions_->order_index_.find({t.segment,t.order});
    auto& o=positions_->orders_[*slot];
    if (o.ack || o.filled || (capture_ && !capture_->can_admit(o.released==o.lots)) ||
        !positions_->change(o,0,o.lots,true)) return Step::Refused;
    const auto step=owner_->withdraw({t.segment,t.order},now);
    if (step==Step::Withdrawn) {
      if (!positions_->change(o,0,o.lots)) {
        gateway_.fail();
        check_account();
        return Step::Isolated;
      }
      positions_->ledger_->release_conversion(t);
      positions_->untrack();
      unreserved_+=o.lots;
      positions_->booked_-=o.lots;
      if (capture_) {
        auto e=event(Action::Withdraw,t.order);
        e.lots=o.lots;
        emit(e,now);
      }
    }
    return step;
  }
  Step submit(Ticket t,Id reference,U now) {
    const auto native=native_offset(t.order);
    if (!current(now) || stage()!=Stage::Ready || !gateway_.instrument_ready() || !reference ||
        !gateway_.owns(t) || positions_->frozen() || !gateway_.supports(native) ||
        reference.view().size()>50) return Step::Refused;
    const auto slot=positions_->owned_index(gateway_.binding().scope,t);
    if (!slot) return Step::Refused;
    // A replay never binds another client reference or consumes a slot
    // reserved for a later acknowledgement or trade.
    const bool prior=gateway_.submitted(t);
    if constexpr (Protocol::vendor==Vendor::Tap) {
      auto& reservation=positions_->orders_[*slot];
      if (!prior && (now<reservation.submit_from || now>reservation.submit_through)) {
        // A later call with a rewound clock cannot revive this reservation.
        reservation.submit_through=0;
        return Step::Refused;
      }
    }
    if (stopped(prior) || (!prior && revised(t))) return Step::Refused;
    // Only the fresh-submission path computes this key. Reuse it for
    // both the session claim and the local report index on this turn.
    CounterSessionIdsV1::ReferenceKey id;
    U number=0;
    if (!prior) {
      if constexpr (requires { gateway_.protocol_.candidate_number(reference); }) {
        number=gateway_.protocol_.candidate_number(reference);
        if (!number || (last_number_ && number<=*last_number_)) return Step::Refused;
      }
      if constexpr (requires { Protocol::valid_reference(reference); }) {
        if (!Protocol::valid_reference(reference)) return Step::Refused;
      }
      if (shared_ids_ ? !shared_ids_->available(reference,id) : !gateway_.unused(reference,id))
        return Step::Refused;
    }
    Fact command{};
    const auto step=owner_->submit({t.segment,t.order},now,command);
    if (step!=Step::Submitted) return step;
    if (capture_) {
      auto e=event(Action::Submit,t.order);
      e.reference=reference; e.event=command.event_id; e.state=bool(gateway_.amendments_);
      e.lots=command.lots; e.ticks=command.plan.limit_price_ticks;
      // The owner has already marked this intent sent. A failed enqueue
      // cannot be retried or released. Leave other live orders serviceable.
      if (!emit(e,now)) return Step::Isolated;
    }
    if (!prior && last_number_) *last_number_=number;
    if (!prior && (!shared_ids_ || shared_ids_->submit_key(id,t.order)) &&
        gateway_.submit_reserved({t,command,reference,native},id)) return step;
    // The original reservation may already be outstanding. Never issue
    // a replacement or release it in response to an encoding failure.
    gateway_.fail();
    check_account();
    disconnect();
    return Step::Isolated;
  }
  void warm_amend_writer() noexcept {
    if (!gateway_.amendments_ || gateway_.applying_) return;
    gateway_.amendments_->warm_writer();
    if constexpr (Protocol::vendor==Vendor::Fix) {
      // No future reference, request or reply is read during the idle wait.
      // Warm preallocated storage for the G frame and incoming ExecID.
      gateway_.protocol_.warm_output();
      gateway_.executions_.warm_status_writer();
    }
  }
  std::optional<WorkingTerms> working(Ticket t) const override {
    auto n=gateway_.tickets_.find({t.order});
    if (!owns(t) || !n) return {};
    const auto& slot=gateway_.slots_[*n];
    if (!slot.acknowledged() || slot.frozen()) return {};
    const auto* book=gateway_.amendments_.get();
    return WorkingTerms{slot.reference(),book ? book->revision(*n) : 1,slot.lots(),
        slot.matched(),book ? book->pending(*n) : 0,slot.limit(),book && book->uncertain(*n)};
  }

  AmendResult amend(const Amend& a,U now) override {
    auto* book=gateway_.amendments_.get();
    const auto t=a.ticket;
    if (!book || !owns(t) || gateway_.applying_) return AmendResult::Refused;
    if (auto prior=book->request(a.id))
      return *prior==a ? AmendResult::Replay : AmendResult::Refused;
    auto n=gateway_.tickets_.find({t.order});
    if (!n || !book->room() || book->pending(*n) || a.revision!=book->revision(*n) ||
        !current(now) || stage()!=Stage::Ready || stopped() || positions_->frozen() ||
        !gateway_.instrument_ready() || revised(t) || !gateway_.supports(gateway_.slots_[*n].request.offset) ||
        gateway_.cancels_.find({a.id}) || (shared_ids_ && (shared_ids_->used(a.id) || shared_ids_->cancelled(a.id))))
      return AmendResult::Refused;
    if constexpr (Protocol::vendor==Vendor::Fix) {
      // An optional pending acknowledgement and a definitive status per
      // in-flight amendment, plus normal acknowledgement/cancel headroom.
      // Exhaustion must be detected before generating a FIX replacement.
      if (gateway_.executions_.status_room()<gateway_.reserved_statuses()+2)
        return AmendResult::Refused;
    }
    auto& slot=gateway_.slots_[*n];
    constexpr bool rename=Protocol::vendor==Vendor::Fix || Protocol::vendor==Vendor::Cqg;
    CounterSessionIdsV1::ReferenceKey alias;
    if (!slot.acknowledged() || slot.frozen() || slot.completed || slot.deferred ||
        slot.cancel_id() || slot.request.ticket!=t || a.reference.view().size()>50 ||
        (rename ? !gateway_.unused(a.reference,alias) ||
                  (shared_ids_ && !shared_ids_->available_key(a.reference,alias))
                : a.reference!=slot.reference())) return AmendResult::Refused;
    AmendCommand command{t,slot.accepted,a.id,a.revision,a.lots,a.limit_ticks,a.reference};
    auto& live=command.current;
    live.filled=slot.matched();
    live.state=live.filled ? State::Partial : State::Working;
    const auto& b=gateway_.binding();
    if (!valid_amend_command(command) ||
        !owner_->authorize_amend({t.segment,t.order},b.scope,live.filled,a.lots,a.limit_ticks,now))
      return AmendResult::Refused;
    // The protocol validates and encodes privately. Only publish its
    // message and consume its sequence after this owner-side commit.
    auto refused=AmendResult::Refused;
    const auto capture=[&](U tip) {
      if (capture_) {
        auto e=event(Action::Amend,t.order);
        e.request=a.id; e.revision=a.revision; e.reference=a.reference;
        e.system=live.system; e.server=live.server;
        e.lots=a.lots; e.ticks=a.limit_ticks; e.cumulative=live.filled;
        if (!emit(e,now,tip)) {
          // Keep the original order live for fills and protective cancels.
          refused=AmendResult::Frozen;
          return false;
        }
      }
      return true;
    };
    const auto commit=[&] {
      // Borrow the stack callback only for this synchronous in-memory turn.
      if (owner_->tracks_amendments_) {
        if (owner_->request_amend_if({t.segment,t.order},b.scope,
            {a.id,a.revision,a.lots,a.limit_ticks},live.filled,now,std::cref(capture))!=Step::AmendRequested)
          return false;
      } else if (!capture(0)) return false;
      if (!book->record_checked(*n,a,live.reference,rename ? &alias : nullptr) ||
          (shared_ids_ && !shared_ids_->changed(a,rename))) {
        refused=freeze_amend();
        return false;
      }
      return true;
    };
    if constexpr (requires { gateway_.protocol_.amend_if(b,command,commit); }) {
      if (!gateway_.protocol_.amend_if(b,command,commit)) return refused;
    } else return AmendResult::Refused;
    return AmendResult::Requested;
  }

  AmendResult amend_unknown(Ticket t,U id,U now) override {
    auto n=gateway_.tickets_.find({t.order});
    if (!n || !id || !owns(t) || !gateway_.amendments_ || gateway_.applying_ ||
        gateway_.amendments_->pending(*n)!=id || !owner_->tick(now)) return AmendResult::Refused;
    const auto& live=gateway_.slots_[*n].accepted;
    const auto& a=*gateway_.amendments_->request(id);
    AmendReport unknown{id,live.reference,a.reference,live.system,live.server};
    unknown.native_system=live.native_system;
    return amended(*n,unknown,now,Origin::Owner);
  }

  template<class P=Protocol>
  AmendResult amend_report(U connection,const typename P::NativeAmend& raw,U now) {
    return receive_amend<P,false>(connection,raw,now,nullptr);
  }
  // Offline attribution only. The normal specialization has no clock reads.
  struct AmendTiming { U decoded{},located{}; };
  template<class P=Protocol>
  AmendResult trace_amend_report(U connection,const typename P::NativeAmend& raw,U now,
                                 AmendTiming& timing) {
    timing={};
    return receive_amend<P,true>(connection,raw,now,&timing);
  }
private:
  template<class P,bool Trace>
  AmendResult receive_amend(U connection,const typename P::NativeAmend& raw,U now,
                            AmendTiming* timing) {
    if (!gateway_.amendments_ || !gateway_.servicing() || gateway_.applying_ ||
        connection!=gateway_.connection_ || !owner_->tick(now)) return freeze_amend();
    auto r=gateway_.protocol_.decode_amend(gateway_.binding(),raw);
    if constexpr (Trace) timing->decoded=trace_time();
    if (!r || !r->system || !r->previous || !r->reference ||
        r->reference.view().size()>50 || r->previous.view().size()>50) return freeze_amend();
    auto n=gateway_.systems_.find(offline::native_id_key<11>(r->system.view(),r->server));
    if (!n || !owns(gateway_.slots_[*n].request.ticket)) return freeze_amend();
    if constexpr (Trace) timing->located=trace_time();
    return amended(*n,*r,now,Origin::Push);
  }
  static U trace_time() noexcept {
    using namespace std::chrono;
    return U(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
  }
  AmendResult freeze_amend() {
    gateway_.fail();
    check_account();
    return AmendResult::Frozen;
  }
  AmendResult amended(std::size_t n,const AmendReport& r,U now,Origin origin) {
    auto& slot=gateway_.slots_[n];
    auto& book=*gateway_.amendments_;
    if constexpr (Protocol::vendor==Vendor::Cqg) {
      if (r.state==AmendState::Accepted && (!r.native_system ||
          gateway_.systems_.find(offline::native_id_key<11>(r.native_system.view()))))
        return freeze_amend();
    }
    if (r.state==AmendState::Accepted && slot.deferred) return freeze_amend();
    const U order=slot.request.ticket.order;
    if (!status_id(r.report_id,order) || (shared_ids_ && r.native_system &&
        r.state==AmendState::Accepted && !shared_ids_->new_system(r.native_system,order)))
      return freeze_amend();
    U id{};
    const auto result=book.notice(n,r,slot.accepted,slot.matched(),slot.completed,gateway_.executions_,id);
    if (result==AmendResult::Replay) return result;
    if (owner_->tracks_amendments_ &&
        (result==AmendResult::Accepted || result==AmendResult::Rejected)) {
      const auto& a=*book.request(id);
      const bool accepted=result==AmendResult::Accepted;
      if (owner_->resolve_amend({segment_,order},gateway_.binding().scope,
          {id,a.revision,a.lots,a.limit_ticks},slot.matched(),
          accepted ? Owner::AmendOutcome::Accepted : Owner::AmendOutcome::Rejected,now)!=
          (accepted ? Step::AmendAccepted : Step::AmendRejected)) return freeze_amend();
    }
    if (result==AmendResult::Accepted)
      positions_->lookup(gateway_.binding().scope,segment_,order)->live_lots=slot.lots();
    if (result==AmendResult::Unknown) {
      gateway_.restrict_new(Restriction::UncertainAction);
      if (account_stop_) *account_stop_=1;
    }
    if (capture_ && id) {
      // A conflicting reply to a known request is evidence of isolation,
      // never an applied amendment. Keep the normalized terms for audit.
      const bool conflict=result==AmendResult::Frozen;
      auto e=event(conflict ? Action::Isolated : Action::AmendNotice,order,origin);
      e.request=id; e.revision=book.request(id)->revision; e.reference=r.reference;
      e.system=r.system; e.server=r.server; e.execution=r.native_system ? r.native_system : r.report_id;
      e.state=U(r.state); e.target=U(r.error);
      e.lots=r.lots; e.ticks=r.limit_ticks; e.cumulative=r.lots ? r.filled : slot.matched();
      emit(e,now);
      if (conflict) reported_isolation_=true;
    }
    return result==AmendResult::Frozen ? freeze_amend() : result;
  }
public:
  Step cancel(Ticket t,U id,U now) {
    if (!owns(t) || !gateway_.can_cancel(t,id) ||
        (gateway_.amendments_ && gateway_.amendments_->request(id)) ||
        (shared_ids_ && (shared_ids_->used(id) ||
            (shared_ids_->cancelled(id) && !gateway_.cancels_.find({id}))))) return Step::Refused;
    Fact command{};
    const auto step=owner_->cancel({t.segment,t.order},id,now,command);
    if (step!=Step::CancelRequested) return step;
    if (capture_) {
      auto e=event(Action::Cancel,t.order);
      e.cancel=id; e.event=command.event_id;
      emit(e,now);
    }
    if ((!shared_ids_ || shared_ids_->cancelling(id,t.order)) &&
        gateway_.cancel({t,command})) return step;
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

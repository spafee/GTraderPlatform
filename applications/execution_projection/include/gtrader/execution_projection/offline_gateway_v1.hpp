#pragma once
#include <gtrader/execution_projection/counter_gateway_v1.hpp>
#include <gtrader/execution_projection/counter_amend_v1.hpp>
#include <gtrader/execution_projection/offline_order_v1.hpp>
#include <gtrader/runtime/fixed_index_v1.hpp>
#include <gtrader/execution_projection/counter_native_events_v1.hpp>
#include <atomic>
#include <memory>
#include <utility>
#include <vector>

namespace gtrader::execution_projection::counter {

// Shared across all protocol instantiations. Cold activation only, never
// issued from the trading loop. Refuse exhaustion instead of wrapping.
inline U next_ticket_issuer() {
  static std::atomic<U> next{1};
  auto n=next.load(std::memory_order_relaxed);
  while (n!=UINT64_MAX) {
    if (next.compare_exchange_weak(n,n+1,std::memory_order_relaxed)) return n;
  }
  return 0;
}

// One immutable source per owner. Protocol translates SDK records only.
// No network, thread handoff or persistent storage is reachable here.
template<class Protocol>
class OfflineGatewayV1 final:public ICounterGateway {
  struct Slot final:offline::OfflineOrderV1 {
    // begin() owns the original command for the lifetime of the slot.
    // Amendments change the accepted terms, never this submission.
    struct Submission {
      Ticket ticket{};
      Id reference;
      Offset offset{};
    } request;
    const Fact& original_command() const { return order_; }
    Order accepted{};
    using OfflineOrderV1::begin;
    using OfflineOrderV1::cancel_id;
    std::optional<NativeActionError> submit_error,cancel_error;
    bool rejected{},completed{};
    unsigned char status_mask{};
    const Id& reference() const { return acknowledged() ? accepted.reference : request.reference; }
    U lots() const { return acknowledged() ? accepted.lots : order_.lots; }
    Amount limit() const {
      return acknowledged() ? accepted.limit_ticks : order_.plan.limit_price_ticks;
    }
    std::optional<Order> deferred;
    using OfflineOrderV1::acknowledged;
    using OfflineOrderV1::revise;
    using OfflineOrderV1::request_cancel;
    using OfflineOrderV1::fill_ticks;
    using OfflineOrderV1::matched;
    offline::Update observe(const Order& r,offline::Stamp stamp) {
      if (r.native_system!=accepted.native_system || (r.cancel_id && r.cancel_id!=cancel_id()) || r.lots!=lots() || r.side!=order_.plan.side ||
          r.limit_ticks!=limit() || r.offset!=request.offset || r.reference!=reference() ||
          r.filled>r.lots || (accepted.system && (r.system!=accepted.system ||
          r.server!=accepted.server))) return freeze();
      if (rejected && (r.state!=State::Rejected || r.system!=accepted.system ||
          r.server!=accepted.server)) return freeze();
      if (acknowledged() && r.filled>matched() &&
          (r.state==State::Partial || r.state==State::Filled || r.state==State::Cancelled ||
           r.state==State::CancelPending)) {
        if (deferred && *deferred!=r) return freeze();
        deferred=r;
        return {offline::Result::Pending};
      }
      switch (r.state) {
        case State::Pending:
          if (acknowledged() || r.filled || matched()) return freeze();
          if (r.system) accepted=r;
          return {offline::Result::Pending};
        case State::Rejected:
          if (r.filled) return freeze();
          accepted=r;
          rejected=true;
          return reject(stamp);
        case State::CancelPending:
          if (r.filled!=matched() || r.filled>=r.lots || !cancelling(r.system.view())) return freeze();
          return {offline::Result::Pending};
        case State::Cancelled:
          return cancelled(r.system.view(),r.filled,stamp);
        case State::Working:
        case State::Partial:
        case State::Filled:
          if (!r.system || (r.state==State::Working && r.filled) ||
              (r.state==State::Partial && (!r.filled || r.filled>=r.lots)) ||
              (r.state==State::Filled && r.filled!=r.lots)) return freeze();
          accepted=r;
          return working(r.system.view(),r.filled,stamp);
        default: return freeze();
      }
    }
  };

  const Binding binding_;
  IReportSink& sink_;
  Protocol protocol_{};
  const CounterHistoryBudgetV1 history_;
  std::unique_ptr<Slot[]> slots_;
  const std::size_t capacity_;
  std::size_t used_{},ordinary_statuses_{};
  std::size_t reserved_statuses() const noexcept {
    return ordinary_statuses_+(amendments_ ? amendments_->pending_statuses() : 0);
  }
  // Never scan previous orders on a callback. Lossless external keys
  // retain up to 80 bytes plus server identity.
  runtime::FixedIndexV1<1> tickets_,plans_,reservations_,cancels_;
  using ReferenceKey=runtime::FixedIndexV1<7>::Key;
  // IBKR strategies may alternate on one account's numeric ID stream.
  // The account index still sees every ID, while this binding sees a stride.
  static constexpr bool strided_ids=Protocol::vendor==Vendor::Ibkr;
  runtime::FixedIndexV1<7,strided_ids> references_;
  runtime::FixedIndexV1<11,strided_ids> systems_;
  offline::ExecutionLedgerV1 executions_;
  std::unique_ptr<CounterAmendBookV1> amendments_,spare_amendments_;
  bool pending(std::size_t n) const { return amendments_ && amendments_->pending(n); }
  std::optional<std::size_t> resolve(const Id& ref) const {
    auto i=references_.find(key<7>(ref.view()));
    return i || !amendments_ ? i : amendments_->resolve(ref);
  }
  Restriction restriction_{};
  U issuer_{};
  std::optional<Instrument> instrument_;
  template<std::size_t N> static std::array<U,N> key(Text id,char server=0) {
    return offline::native_id_key<N>(id,server);
  }
  Stage stage_{Stage::Offline};
  bool read_only_{},subscribed_{},applying_{};
  // A halt constrains new risk, never the processing of outstanding
  // cancellations and reports. Reopening needs a new independent binding.
  bool halted_{},verified_instrument_{};
  U connection_{},segment_{},next_event_{},sequence_{2};
  std::optional<Quote> book_;
  Clock clock_{};
  Request query_{};
  bool querying_{},complete_{};
  std::vector<Row> rows_;
  // Only pre-acknowledgement trades use this bounded queue. A cumulative
  // status never creates a fill. Every trade still requires exact identity.
  std::vector<Trade> early_;
  const std::size_t max_early_;
  const std::size_t max_rows_;

  bool logged_in() const {
    return stage_==Stage::Synchronizing || servicing() || stage_==Stage::ReadOnly;
  }
  bool restrict_new(Restriction reason) {
    if (!servicing()) return fail();
    stage_=Stage::Restricted;
    if (restriction_==Restriction::None) restriction_=reason;
    book_.reset();
    return false;
  }
  bool query_failed() {
    querying_=complete_=false;
    rows_.clear();
    return restrict_new(Restriction::QueryFailure);
  }
  bool fail() {
    stage_=Stage::Frozen;
    read_only_=true;
    book_.reset();
    subscribed_=querying_=complete_=false;
    return false;
  }
  Outcome isolate() {
    fail();
    return Outcome::Frozen;
  }
  bool page_valid(Page p) const {
    return logged_in() && querying_ && p.request==query_ && !p.error;
  }
  Outcome apply(const Slot& slot,offline::Update update,Id execution={}) {
    switch (update.result) {
      case offline::Result::Frozen: return isolate();
      case offline::Result::Duplicate: return Outcome::Duplicate;
      case offline::Result::Pending: return Outcome::Pending;
      case offline::Result::Emit: break;
    }
    if (sequence_==UINT64_MAX || next_event_==UINT64_MAX) return isolate();
    const auto& s=slot.request;
    applying_=true;
    const bool ok=sink_.apply({s.ticket,binding_.scope,update.fact,slot.reference(),
                               slot.accepted.system,execution,slot.accepted.server,s.offset});
    applying_=false;
    if (!ok || !servicing()) return isolate();
    ++sequence_;
    ++next_event_;
    return Outcome::Applied;
  }
public:
  OfflineGatewayV1(Binding binding,IReportSink& sink,std::size_t orders,std::size_t rows,std::size_t fills,std::size_t early=16,
                   std::size_t corrections=0,CounterHistoryBudgetV1 history={})
      :binding_(std::move(binding)),sink_(sink),
       history_(history.checked(Protocol::vendor,orders,fills)),slots_(std::make_unique<Slot[]>(orders)),
       capacity_(orders),ordinary_statuses_(Protocol::vendor==Vendor::Fix ?
             orders*CounterHistoryBudgetV1::order_statuses : 0),
       tickets_(orders),plans_(orders),reservations_(orders),cancels_(orders),
       references_(orders),systems_(orders),executions_(fills,history_.fix_statuses),
       max_early_(std::min(fills,early)),max_rows_(rows) {
    // Extra execution space is separate from the admission budget. One
    // downward correction can add one independent historical fill row.
    if (corrections && !executions_.reserve(corrections)) throw std::length_error("corrections");
    early_.reserve(max_early_);
    rows_.reserve(rows);
  }
  OfflineGatewayV1(const OfflineGatewayV1&)=delete;
  OfflineGatewayV1& operator=(const OfflineGatewayV1&)=delete;
  // Owner idle hint only. Slot[] is fully constructed at activation.
  void warm_next() noexcept {
    if (applying_ || used_>=capacity_) return;
    const auto bytes=std::as_bytes(std::span{&slots_[used_],1});
    (void)*static_cast<const volatile std::byte*>(bytes.data());
#if defined(__GNUC__) || defined(__clang__)
    for (std::size_t i=0;i<bytes.size();i+=64) __builtin_prefetch(bytes.data()+i);
    __builtin_prefetch(&bytes.back());
#endif
    if constexpr (requires { protocol_.warm_output(); }) protocol_.warm_output();
    tickets_.warm_next();
    plans_.warm_next();
    reservations_.warm_next();
    references_.warm_next();
    systems_.warm_next();
  }
  const Protocol& protocol() const { return protocol_; }
  const Binding& binding() const override { return binding_; }
  Stage stage() const override { return stage_; }

  bool servicing() const { return stage_==Stage::Ready || stage_==Stage::Restricted; }
  Restriction restriction() const override { return restriction_; }
  Ticket identify(U order) const override {
    return servicing() && order ? Ticket{segment_,order,issuer_} : Ticket{};
  }
  bool owns(Ticket t) const { return t.issuer && t==identify(t.order); }
  std::size_t fill_room() const { return executions_.remaining(); }
  const offline::ExecutionLedgerV1::Record* execution(Text id) const { return executions_.find(id); }
  bool supports(Offset offset) const {
    if (!capabilities(Protocol::vendor).supports(offset)) return false;
    if constexpr (requires { Protocol::supports(Instrument{},offset); })
      return instrument_ && Protocol::supports(*instrument_,offset);
    return true;
  }
  bool connect(U connection) override {
    if (stage_!=Stage::Offline || connection<=connection_ || !binding_.valid() ||
        binding_.vendor!=Protocol::vendor || !capacity_ || !max_rows_) return false;
    connection_=connection;
    protocol_=Protocol{};
    verified_instrument_=false;
    instrument_.reset();
    query_={};
    stage_=Stage::Connecting;
    return true;
  }
  bool login(U connection,const typename Protocol::Login& response) {
    if (stage_!=Stage::Connecting || connection_!=connection) return fail();
    // Compare query evidence with the gateway's generation, never a value
    // sourced solely from the login payload.
    if constexpr (requires { protocol_.login(binding_,response,connection_); }) {
      if (!protocol_.login(binding_,response,connection_)) return fail();
    } else if (!protocol_.login(binding_,response)) return fail();
    stage_=read_only_ ? Stage::ReadOnly : Stage::Synchronizing;
    return true;
  }
  bool activate(const Permit& grant) override {
    if (stage_!=Stage::Synchronizing || halted_ || querying_ || !grant.exclusive || grant.scope!=binding_.scope ||
        grant.connection!=connection_ || !grant.segment || !grant.first_event) return false;
    if (grant.atomic_amend) {
      // Immediate-only encoders cannot keep rejected amendments private.
      if constexpr (!requires { protocol_.amend_if(binding_,AmendCommand{},[]{return true;}); })
        return false;
      if (!capabilities(binding_.vendor).amend) return false;
      try {
        amendments_=spare_amendments_ ? std::move(spare_amendments_) :
            std::make_unique<CounterAmendBookV1>(capacity_,history_.amendments);
      } catch (const std::bad_alloc&) { return false; }
    }
    issuer_=next_ticket_issuer();
    if (!issuer_) return fail();
    segment_=grant.segment;
    next_event_=grant.first_event;
    stage_=Stage::Ready;
    return true;
  }
  void disconnect() override {
    // Old evidence is retained. A re-login after activation never renews
    // a previous grant; only read-only observation can resume here.
    read_only_|=servicing() || stage_==Stage::Frozen || used_!=0;
    stage_=Stage::Offline;
    subscribed_=querying_=complete_=false;
    book_.reset();
  }

  SessionEvent admin(U connection,Text bytes) requires requires(Protocol& p) { p.admin(bytes); } {
    if (logged_in() && connection==connection_) {
      auto event=protocol_.admin(bytes);
      if (event==SessionEvent::Logout) disconnect();
      if (event!=SessionEvent::Invalid) return event;
    }
    fail();
    return SessionEvent::Invalid;
  }

  bool subscribe() override {
    if (!logged_in() || subscribed_ || !protocol_.subscription(binding_,true)) return false;
    subscribed_=true;
    return true;
  }
  bool unsubscribe() override {
    if (!logged_in() || !subscribed_ || !protocol_.subscription(binding_,false)) return false;
    subscribed_=false;
    book_.reset();
    return true;
  }
  const Quote* latest() const override { return book_ ? &*book_ : nullptr; }
  bool depth(Clock c,const typename Protocol::Depth& native) {
    if (!logged_in() || !subscribed_) return false;
    if (c.connection!=connection_) return fail();
    // Decode exactly once. FIX consumes its inbound sequence here and IBKR
    // has already checked the tick grid while validating the native depth.
    const auto b=[&]() -> std::optional<TickBook> {
      if constexpr (requires { protocol_.decode_ticks(binding_,native); }) {
        return protocol_.decode_ticks(binding_,native);
      } else {
        const auto book=[&] {
          if constexpr (requires { protocol_.decode(binding_,native,c); })
            return protocol_.decode(binding_,native,c);
          else return protocol_.decode(binding_,native);
        }();
        if (!book) return {};
        return TickBook{ticks(binding_,book->bid).value_or(0),ticks(binding_,book->ask).value_or(0),
                        book->bid_lots,book->ask_lots};
      }
    }();
    if (!b && Protocol::vendor==Vendor::Fix) return fail();
    if (!b || b->bid<=0 || b->bid>=b->ask || b->ask>1'000'000'000 ||
        !b->bid_lots || !b->ask_lots || !c.sequence ||
        c.sequence!=clock_.sequence+1 || !c.exchange_ns || c.exchange_ns>c.receive_ns ||
        c.exchange_ns<clock_.exchange_ns || c.receive_ns<clock_.receive_ns) return restrict_new(Restriction::MarketData);
    const auto& s=binding_.scope;
    book_=Quote{{s.tenant_id,s.feed_id,s.feed_partition,s.feed_epoch},c.sequence,
                s.venue_id,s.instrument_id,c.exchange_ns,c.receive_ns,binding_.day(),
                b->bid,b->ask,b->bid_lots,b->ask_lots};
    clock_=c;
    return true;
  }

  bool instrument_ready() const {
    return logged_in() && verified_instrument_ && !halted_ &&
           !(querying_ && query_.kind==Query::Instrument);
  }
  bool query(Request r) override {
    if (!logged_in() || querying_ || r.connection!=connection_ || r.id<=query_.id ||
        r.id>INT32_MAX || r.kind<Query::Instrument || r.kind>Query::Trade) return false;
    if constexpr (requires { protocol_.request(binding_,r); }) {
      if (!protocol_.request(binding_,r)) return false;
    } else if (!protocol_.request(binding_,r.kind)) return false;
    query_=r;
    rows_.clear();
    complete_=false;
    querying_=true;
    return true;
  }
private:
  bool finish(Page p) {
    if (!page_valid(p) || !p.last) return query_failed();
    if (query_.kind==Query::Instrument) {
      if (rows_.size()!=1) return fail();
      verified_instrument_=true;
    }
    querying_=false;
    complete_=true;
    return true;
  }
public:
  bool end(Page p) {
    if constexpr (requires { Protocol::last_row_required; })
      if (Protocol::last_row_required) return fail();
    return finish(p);
  }
  template<class T> bool page(Page p,const T* value) {
    if (!page_valid(p)) return query_failed();
    if (!value) return end(p);
    const auto decoded=[&] {
      if constexpr (requires { protocol_.decode_query(binding_,p,*value); })
        return protocol_.decode_query(binding_,p,*value);
      else if constexpr (requires { protocol_.decode_query(binding_,*value); })
        return protocol_.decode_query(binding_,*value);
      else return protocol_.decode(binding_,*value);
    }();
    if (!decoded && Protocol::vendor==Vendor::Fix) return fail();
    if (!decoded || rows_.size()==max_rows_) return query_failed();
    Row row=*decoded;
    if (row.index()!=static_cast<std::size_t>(query_.kind)) return fail();
    if constexpr (requires { Protocol::accepts(char{},Offset{}); }) {
      if (instrument_) {
        const auto mode=instrument_->native_close_mode;
        if (auto* i=std::get_if<Instrument>(&row); i && i->native_close_mode!=mode)
          return query_failed();
        if (auto* o=std::get_if<Order>(&row); o && !Protocol::accepts(mode,o->offset))
          return query_failed();
        if (auto* t=std::get_if<Trade>(&row); t && !Protocol::accepts(mode,t->offset))
          return query_failed();
      }
    }
    if (const auto* i=std::get_if<Instrument>(&row)) {
      if (!rows_.empty() || i->tick!=binding_.reference.instrument.price_tick ||
          i->multiplier!=binding_.reference.instrument.contract_multiplier) return fail();
      instrument_=*i;
      halted_|=!i->tradable;
    }
    rows_.push_back(row);
    return !p.last || finish(p);
  }
  std::optional<std::span<const Row>> rows(Request r) const override {
    if (!complete_ || !logged_in() || r!=query_) return {};
    return std::span<const Row>(rows_);
  }

  bool submit(const Submit& s) override {
    // Bare low-level fixtures never receive authority to consume positions.
    ReferenceKey id;
    return s.offset==Offset::Open && !submitted(s.ticket) &&
           unused(s.reference,id) && submit_reserved(s,id);
  }
private:
  template<class> friend class ContinuousCounterV1;
  // Check the venue identity before the owner records a cancellation.
  // Pending notifications may already have a system ID. Conversely, an
  // earlier Filled status can outlive a correction to the matched lots.
  std::optional<std::size_t> cancel_slot(Ticket t,U id) const {
    if (!id || !owns(t) || applying_) return {};
    if constexpr (Protocol::vendor==Vendor::Ctp) {
      if (id>INT32_MAX) return {};
    }
    const auto index=tickets_.find({t.order});
    if (!index) return {};
    const auto& slot=slots_[*index];
    const auto& order=slot.accepted;
    if (slot.request.ticket!=t || !slot.acknowledged() || slot.frozen() ||
        !order.system || pending(*index) || slot.completed ||
        systems_.find(key<11>(order.system.view(),order.server))!=index ||
        slot.matched()>=slot.lots()) return {};
    // Exact retries reach the owner's replay check, never another withdraw.
    const auto prior=cancels_.find({id});
    if (slot.cancel_id()) return slot.cancel_id()==id && prior==index ? index : std::nullopt;
    // A partial cumulative report still leaves a working remainder. Wait
    // for individual fills before interpreting a terminal or cancel status.
    if (prior || (slot.deferred && slot.deferred->state!=State::Partial)) return {};
    return index;
  }
  bool can_cancel(Ticket t,U id) const { return cancel_slot(t,id).has_value(); }
  bool revise(Ticket t,Text id,U next) {
    auto index=tickets_.find({t.order});
    if (!index || !owns(t)) return false;
    auto& slot=slots_[*index];
    if (!slot.revise(id,next) || slot.matched()>slot.lots()) return false;
    slot.completed|=slot.matched()==slot.lots();
    return true;
  }
  bool submitted(Ticket ticket) const { return tickets_.find({ticket.order}).has_value(); }
  bool unused(const Id& ref) const {
    ReferenceKey id;
    return unused(ref,id);
  }
  bool unused(const Id& ref,ReferenceKey& id) const {
    // Admission reserves every alias. Only report routing needs to resolve
    // whether an alias was accepted and which slot it names.
    const auto text=ref.view();
    if (text.empty() || text.size()>50) return false;
    id=key<7>(text);
    return !references_.find(id) && (!amendments_ || !amendments_->reserved_key(id));
  }
  // Both entry points preflight ticket and reference uniqueness on the
  // same single-owner turn. No callback may interleave with admission.
  bool submit_reserved(const Submit& s,const ReferenceKey& id) {
    const auto& f=s.command;
    if (stage_!=Stage::Ready || applying_ || halted_ ||
        (querying_ && query_.kind==Query::Instrument) || !supports(s.offset) ||
        !s.reference || !owns(s.ticket) || s.ticket.order!=f.plan.order_id || f.lots>fill_room() ||
        used_==capacity_) return false;
    if (s.reference.view().size()>50 || plans_.find({f.plan.plan_id}) ||
        reservations_.find({f.plan.reservation_id})) return false;
    auto& slot=slots_[used_];
    if (!slot.begin(binding_.scope,f,decimal(binding_.reference.instrument.price_tick),executions_) ||
        !protocol_.insert(binding_,s) || !tickets_.insert({s.ticket.order},used_) ||
        !references_.insert(id,used_) ||
        !plans_.insert({f.plan.plan_id},used_) ||
        !reservations_.insert({f.plan.reservation_id},used_)) return fail();
    slot.request={s.ticket,s.reference,s.offset};
    ++used_;
    return true;
  }
public:
  bool cancel(const Cancel& c) override {
    const auto index=cancel_slot(c.ticket,c.command.event_id);
    if (!index) return false;
    auto& slot=slots_[*index];
    if (!slot.request_cancel(c.command)) return false;
    return (protocol_.withdraw(binding_,c,slot.accepted) &&
            cancels_.insert({c.command.event_id},*index)) || fail();
  }
  // A negative action response is not a terminal order report. Keep
  // evidence and original holds until a separately verified resolution.
  Outcome action_error(const NativeActionError& e) {
    if (!servicing() || applying_ || e.vendor!=binding_.vendor || e.scope!=binding_.scope ||
        e.account!=binding_.investor || e.connection!=connection_ || !e.error ||
        !e.reference || e.reference.view().size()>50 || !e.request_id) return isolate();
    const auto index=resolve(e.reference);
    if (!index) return isolate();
    auto& slot=slots_[*index];
    const bool submit=e.kind==MemoryRouteKindV1::Submit;
    if (e.reference!=slot.reference() || (!submit && e.kind!=MemoryRouteKindV1::CancelRequest) ||
        (submit ? slot.original_command().event_id : slot.cancel_id())!=e.request_id)
      return isolate();
    auto& prior=submit ? slot.submit_error : slot.cancel_error;
    if (prior) return *prior==e ? Outcome::Duplicate : isolate();
    prior=e;
    restrict_new(Restriction::UncertainAction);
    return Outcome::Pending;
  }
  std::optional<NativeActionError> action_failure(Ticket t,bool cancel) const {
    if (!owns(t)) return {};
    auto n=tickets_.find({t.order});
    if (!n) return {};
    return cancel ? slots_[*n].cancel_error : slots_[*n].submit_error;
  }
  Outcome order(U connection,const typename Protocol::NativeOrder& native) {
    if (!servicing() || applying_ || connection!=connection_) return isolate();
    auto r=protocol_.decode(binding_,native);
    if (!r || !r->reference || r->reference.view().size()>50 || r->system.view().size()>80)
      return isolate();
    sink_.notice(*r);
    auto index=resolve(r->reference);
    if (!index) return isolate();
    if (r->report_id) {
      // Only the first observation of each ordinary state spends a reserved
      // slot. Extra ExecIDs must not consume a sibling's cancel/replace room.
      auto& target=slots_[*index];
      if (r->state==State::Unknown || r->state>State::CancelPending) return isolate();
      const auto bit=1U<<unsigned(r->state);
      const bool first=ordinary_statuses_ && !(target.status_mask&bit);
      if (!executions_.status(r->report_id.view(),capacity_*std::size_t(r->state)+*index,
                              reserved_statuses()-first) ||
          !sink_.status_id(r->report_id,target.request.ticket.order)) return isolate();
      target.status_mask|=bit;
      ordinary_statuses_-=first;
    }
    if (r->system) {
      if (amendments_ && amendments_->known_system(r->system)) return isolate();
      auto k=key<11>(r->system.view(),r->server);
      const auto previous=systems_.find(k);
      if (previous ? *previous!=*index : !systems_.insert(k,*index)) return isolate();
    }
    auto& slot=slots_[*index];
    const auto outcome=apply(slot,slot.observe(*r,{sequence_,next_event_}));
    if (outcome==Outcome::Frozen) return outcome;
    if (slot.deferred) restrict_new(Restriction::UnmatchedReport);
    if (!slot.acknowledged() || early_.empty()) return outcome;
    for (auto i=early_.begin();i!=early_.end();) {
      if (i->reference && i->reference==r->reference &&
          (i->system!=r->system || i->server!=r->server)) return isolate();
      if (i->system!=r->system || i->server!=r->server) { ++i; continue; }
      if (post_trade(*index,*i)==Outcome::Frozen) return Outcome::Frozen;
      i=early_.erase(i);
    }
    return outcome;
  }
  Outcome trade(U connection,const typename Protocol::NativeTrade& native) {
    if (!servicing() || applying_ || connection!=connection_) return isolate();
    auto r=protocol_.decode(binding_,native);
    if (!r || !r->system || !r->execution || r->system.view().size()>80 ||
        r->execution.view().size()>80) return isolate();
    sink_.notice(*r);
    if constexpr (requires { Protocol::accepts(char{},Offset{}); })
      if (instrument_ && !Protocol::accepts(instrument_->native_close_mode,r->offset)) return isolate();
    const auto index=systems_.find(key<11>(r->system.view(),r->server));
    if (!index || !slots_[*index].acknowledged()) {
      if (!used_ || (r->reference && (r->reference.view().size()>50 ||
          !resolve(r->reference)))) return isolate();
      for (const auto& old:early_) {
        if (old.execution==r->execution) return old==*r ? Outcome::Duplicate : isolate();
      }
      if (early_.size()==max_early_) return isolate();
      early_.push_back(*r);
      restrict_new(Restriction::UnmatchedReport);
      return Outcome::Pending;
    }
    return post_trade(*index,*r);
  }
private:
  Outcome post_trade(std::size_t n,const Trade& trade) {
    auto& slot=slots_[n];
    const auto* r=&trade;
    const auto& original=slot.original_command();
    if (r->side!=original.plan.side || r->offset!=slot.request.offset)
      return isolate();
    const auto* previous=executions_.find(r->execution.view());
    const auto version=previous ? previous->amendment : amendments_ ? amendments_->version(n) : 0;
    const auto* change=version ? &amendments_->terms(version) : nullptr;
    const auto& reference=change ? change->reference : slot.request.reference;
    const U total=change ? change->lots : original.lots;
    const auto limit=change ? change->limit_ticks : original.plan.limit_price_ticks;
    if ((version ? amendments_->native_system(version)!=r->native_system : bool(r->native_system)) ||
        (r->reference && reference!=r->reference) ||
        (r->terms && (!r->terms->cumulative || r->terms->original!=total ||
                      r->terms->limit!=limit)) ||
        (!previous && (slot.matched()>total || r->lots>total-slot.matched() ||
            !contracts::within_positive_limit_v1(r->side,limit,r->price_ticks)))) return isolate();
    const auto result=apply(slot,slot.fill_ticks(r->system.view(),r->execution.view(),r->lots,
                 r->price_ticks,{sequence_,next_event_},r->terms ? r->terms->cumulative : 0,version),
                 r->execution);
    if (result==Outcome::Applied) slot.completed|=slot.matched()==slot.lots();
    if (result!=Outcome::Applied || !slot.deferred || slot.matched()<slot.deferred->filled)
      return result;
    auto status=*slot.deferred;
    slot.deferred.reset();
    if (apply(slot,slot.observe(status,{sequence_,next_event_}))==Outcome::Frozen)
      return Outcome::Frozen;
    return result;
  }
};
}

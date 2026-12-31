#pragma once

#include <gtrader/execution/correction_v2.hpp>
#include <gtrader/execution_projection/counter_model_v1.hpp>
#include <gtrader/runtime/fixed_index_v1.hpp>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace gtrader::execution_projection::counter {

// Single-owner position projection for gross and netted books. The owner supplies an
// independently reconciled opening inventory and serializes strategy turns.
// Cash, OMS acceptance and permissions remain with the trading owner. This
// class cannot generate a submission, a cancellation or a fresh permit.
class CounterPositionRiskV1 final {
public:
  friend class CounterRoutesV1;
  template<class> friend class ContinuousCounterV1;
  enum class CloseRule { Explicit, YesterdayFirst, TodayFirst, NetYesterdayFirst };
  static bool compatible(CloseRule rule,Offset offset) {
    return (rule==CloseRule::NetYesterdayFirst)==(offset==Offset::Net);
  }
  struct Initial {
    U long_today{},long_yesterday{},short_today{},short_yesterday{};
    CloseRule close_rule{CloseRule::Explicit};
    bool operator==(const Initial&) const=default;
  };
  struct Buckets {
    U today{},yesterday{},frozen_today{},frozen_yesterday{},pending_open{};
    U available_today() const { return today-frozen_today; }
    U available_yesterday() const { return yesterday-frozen_yesterday; }
    U available() const { return available_today()+available_yesterday(); }
    bool operator==(const Buckets&) const=default;
  };
  // Independent owner evidence. A cancel response, an empty query, a day
  // change or a correction alone cannot close a late-execution window.
  struct Finality {
    U last_event{},filled{},cut{};
    bool absent{},late_window_closed{};
    bool operator==(const Finality&) const=default;
  };

private:
  using Kind=MemoryRouteKindV1;
  struct Reservation {
    Scope scope{};
    U issuer{},lots{},today{},filled{};
    // Optional quote evidence belongs to this reservation, not the latest book.
    U submit_from{},submit_through{UINT64_MAX};
    U live_lots{}; // Amending changes the fill ceiling, never the held prefix.
    Side side{};
    Offset offset{};
    ems::RoutePlanV1 plan{};
    U quote{},ack{},ack_seq{},cancel{},cancel_seq{},cancel_id{},cancel_qty{};
    U last_event{},last_seq{},released{},fill_count{};
    bool rejected{},was_full{},terminal{};
    Finality proof{};
    bool opening() const { return offset==Offset::Open; }
    Direction inventory() const {
      return (side==Side::Buy)==opening() ? Direction::Long : Direction::Short;
    }
  };
  // Fill rows retain their original economics through all revisions.
  // A correction row points back to its exact original fill row.
  struct Change {
    std::size_t target{};
    U event{},sequence{},quantity{};
    Amount ticks{};
    U effective{},revision{},producer{},epoch{};
    bool operator==(const Change&) const=default;
  };
  Binding binding_;
  CloseRule rule_;
  // Inventory survives settlement. Order and execution indexes belong to
  // one retained segment, including its late reports and corrections.
  struct Ledger {
    std::array<Buckets,2> book{};
    // Effective current-day turnover survives segment retirement. The
    // counters include the reconciled intraday lots at cold startup.
    std::array<U,2> turnover{};
    // Exclusive across all strategies and retained segments while a
    // converted intent depends on the current inventory.
    Ticket conversion{};
    U day{},unsettled{};
    bool frozen{},revised{};
    void release_conversion(Ticket t) {
      if (conversion==t) { conversion={}; revised=false; }
    }
    void advance(U next) {
      for (auto& b:book) {
        b.yesterday+=b.today;
        b.frozen_yesterday+=b.frozen_today;
        b.today=b.frozen_today=0;
      }
      turnover={};
      day=next;
    }
  };
  std::shared_ptr<Ledger> ledger_=std::make_shared<Ledger>();
  std::vector<Scope> strategies_;
  runtime::FixedIndexV1<3> strategy_index_;
  std::vector<Reservation> orders_;
  runtime::FixedIndexV1<2> order_index_;
  std::vector<Change> events_;
  runtime::FixedIndexV1<3> event_index_;
  // One possible execution per lot is protected at admission. Historical
  // rows never rotate while this owner can receive corrections.
  std::size_t booked_{};
  // Private to this segment. Accumulate only explicitly reconciled suffixes.
  // Cash remains reserved until the independent business settlement is
  // confirmed and the owner atomically replaces this entire segment.
  U terminal_lots_{},unsettled_{};

  // A full fill can still be corrected before an independent cutoff.
  // Keep per-segment counts so retirement never scans historical orders.
  void track() {
    if (binding_.vendor==Vendor::Tap) { ++unsettled_; ++ledger_->unsettled; }
  }
  void untrack() {
    if (binding_.vendor==Vendor::Tap) { --unsettled_; --ledger_->unsettled; }
  }

  // Reserved storage has no live object at size(). Construct a blank
  // element in spare capacity, then restore the exact published extent.
  void warm_next() noexcept {
    if (ledger_->frozen) return;
    const auto touch=[](auto& rows,auto& index) noexcept {
      if (rows.size()>=index.capacity() || rows.size()>=rows.capacity()) return;
      const auto bytes=std::as_bytes(std::span{&rows.emplace_back(),1});
      (void)*static_cast<const volatile std::byte*>(bytes.data());
#if defined(__GNUC__) || defined(__clang__)
      for (std::size_t i=0;i<bytes.size();i+=64) __builtin_prefetch(bytes.data()+i);
      __builtin_prefetch(&bytes.back());
#endif
      rows.pop_back();
      index.warm_next();
    };
    touch(orders_,order_index_);
    touch(events_,event_index_);
  }

  bool fail() { ledger_->frozen=true; return false; }
  static bool valid(const Buckets& b) {
    return b.frozen_today<=b.today && b.frozen_yesterday<=b.yesterday &&
        b.today<=UINT64_MAX-b.yesterday &&
        b.pending_open<=UINT64_MAX-b.today-b.yesterday;
  }
  static auto strategy_key(const Scope& s) {
    return std::array<U,3>{s.producer_id,s.partition_key,s.epoch};
  }
  bool same_source(const Binding& b) const {
    const auto& own=binding_;
    return b.vendor==own.vendor && b.reference==own.reference && b.broker==own.broker &&
        b.user==own.user && b.investor==own.investor && b.cash_account==own.cash_account &&
        b.exchange==own.exchange && b.contract==own.contract && b.product==own.product &&
        b.currency_group==own.currency_group;
  }
  bool authorized(const Scope& s) const {
    auto i=strategy_index_.find(strategy_key(s));
    return i && strategies_[*i]==s;
  }
  std::optional<std::size_t> owned_index(const Scope& s,Ticket t) const {
    const auto i=order_index_.find_recent({t.segment,t.order});
    return i && orders_[*i].scope==s && orders_[*i].issuer==t.issuer ? i : std::nullopt;
  }
  Reservation* lookup(const Scope& s,U segment,U order) {
    auto i=order_index_.find({segment,order});
    return i && orders_[*i].scope==s ? &orders_[*i] : nullptr;
  }
  // Today's consumption in a prefix of this order. A generic close uses
  // the owner's explicitly pinned allocation rule for the entire lifetime.
  U today(const Reservation& o,U n) const {
    if (o.scope.trading_day!=ledger_->day) return 0;
    if (o.offset==Offset::Close && rule_==CloseRule::YesterdayFirst) {
      const auto prior=o.lots-o.today;
      return n>prior ? n-prior : 0;
    }
    return std::min(n,o.today);
  }
  static bool replace(U& value,U old,U next) {
    // A close can consume the final available lot. Revisions must
    // apply the delta, even when the remaining inventory is zero.
    if (next>=old) {
      if (next-old>UINT64_MAX-value) return false;
      value+=next-old;
    } else {
      if (old-next>value) return false;
      value-=old-next;
    }
    return true;
  }
  // Native N carries no opening/closing designation. Derive the two
  // directional holds from outstanding buys and sells, not from a guess
  // made at admission. A single fill may cross zero. Yesterday-first
  // leaves min(current inventory, today's effective buys/sells) today.
  // A correction can therefore restore prior lots without a history scan.
  static bool project_net(Ledger& next,Side side,__int128_t fill_delta,
                          __int128_t hold_delta,__int128_t turnover_delta) {
    using Wide=__int128_t;
    auto& book=next.book;
    const unsigned own=side==Side::Buy ? 0 : 1;
    const auto outstanding=[&](unsigned i) {
      const auto& opposite=book[1-i];
      return Wide(book[i].pending_open)+opposite.frozen_today+opposite.frozen_yesterday;
    };
    Wide held[]{outstanding(0),outstanding(1)};
    held[own]+=hold_delta;
    const Wide turnover=Wide(next.turnover[own])+turnover_delta;
    const Wide net=Wide(book[0].today)+book[0].yesterday-book[1].today-book[1].yesterday+
                   (own ? -fill_delta : fill_delta);
    if (turnover<0 || turnover>UINT64_MAX || held[own]<0 || held[own]>UINT64_MAX ||
        net>UINT64_MAX || net< -Wide(UINT64_MAX)) return false;
    if (held[own]+turnover>UINT64_MAX) return false;
    next.turnover[own]=U(turnover);
    book={};
    const unsigned live=net<0 ? 1 : 0;
    const U quantity=U(net<0 ? -net : net);
    auto& b=book[live];
    b.today=std::min(quantity,next.turnover[live]);
    b.yesterday=quantity-b.today;
    auto& closing=held[1-live];
    b.frozen_yesterday=std::min(b.yesterday,U(closing));
    closing-=b.frozen_yesterday;
    b.frozen_today=std::min(b.today,U(closing));
    closing-=b.frozen_today;
    for (unsigned i=0;i<2;++i) book[i].pending_open=U(held[i]);
    return valid(book[0]) && valid(book[1]);
  }
  // Stage the entire change before publishing either bucket. A reversal
  // restores a hold rather than making the returned quantity available.
  bool change(Reservation& o,U filled,U released,bool preview=false) {
    if (filled>o.live_lots || released>o.lots-filled) return false;
    if (o.offset==Offset::Net) {
      Ledger candidate=*ledger_;
      const auto delta=__int128_t(filled)-o.filled;
      if (!project_net(candidate,o.side,delta,__int128_t(o.released)-released-delta,
                       o.scope.trading_day==candidate.day ? delta : 0)) return false;
      if (!preview) *ledger_=candidate;
    } else if (!change_gross(o,filled,released,preview)) return false;
    if (preview) return true;
    o.filled=filled;
    o.was_full|=filled==o.live_lots;
    o.released=released;
    return true;
  }
  bool change_gross(const Reservation& o,U filled,U released,bool preview) {
    auto& inventory=ledger_->book[std::size_t(o.inventory())];
    auto b=inventory;
    const U old=today(o,o.filled),next=today(o,filled);
    const U old_prior=o.filled-old,next_prior=filled-next;
    if (o.opening()) {
      if (!replace(b.today,old,next) || !replace(b.yesterday,old_prior,next_prior) ||
          !replace(b.pending_open,o.lots-o.released-o.filled,o.lots-released-filled))
        return false;
    } else {
      // Independently released units are a suffix. They may already be
      // held by another strategy and cannot be charged to this order twice.
      const U before=o.lots-o.released,after=o.lots-released;
      const U before_today=today(o,before),after_today=today(o,after);
      if (!replace(b.today,next,old) || !replace(b.yesterday,next_prior,old_prior) ||
          !replace(b.frozen_today,before_today-old,after_today-next) ||
          !replace(b.frozen_yesterday,before-before_today-old_prior,after-after_today-next_prior))
        return false;
    }
    if (!valid(b)) return false;
    if (preview) return true;
    inventory=b;
    return true;
  }
  bool fill(Reservation& o,std::size_t slot,const Fact& f,bool preview) {
    const std::array<U,3> key{o.scope.venue_session_id,0,f.execution_id};
    if (auto i=event_index_.find(key)) {
      const auto& old=events_[*i];
      return (old.target==slot && old.event==f.event_id && old.sequence==f.source_sequence &&
              old.quantity==f.lots && old.ticks==f.price_ticks) || fail();
    }
    const bool extra=o.fill_count>=o.lots;
    if (o.proof.cut || o.rejected || f.source_sequence<=o.last_seq || f.lots>o.lots-o.filled ||
        (extra && booked_==event_index_.capacity()) || events_.size()==event_index_.capacity() ||
        !change(o,o.filled+f.lots,0,preview)) return fail();
    if (preview) return true;
    if (!event_index_.insert(key,events_.size())) return fail();
    if (extra) ++booked_;
    ++o.fill_count;
    events_.push_back({slot,f.event_id,f.source_sequence,f.lots,f.price_ticks,f.lots});
    o.last_seq=f.source_sequence;
    o.last_event=f.event_id;
    return true;
  }

public:
  CounterPositionRiskV1(const Binding& b,Initial initial,std::size_t orders,std::size_t events,
                        std::span<const Scope> approved={},std::size_t prefault_orders=0)
      : binding_(b),rule_(initial.close_rule),
        strategy_index_(1+approved.size()),order_index_(orders),event_index_(events) {
    ledger_->day=b.scope.trading_day;
    ledger_->book={{{initial.long_today,initial.long_yesterday},
                    {initial.short_today,initial.short_yesterday}}};
    orders_.reserve(orders);
    events_.reserve(events);
    strategies_.reserve(1+approved.size());
    if (rule_==CloseRule::NetYesterdayFirst) {
      if (b.vendor!=Vendor::Tap || ((initial.long_today || initial.long_yesterday) &&
          (initial.short_today || initial.short_yesterday))) {
        ledger_->frozen=true;
        return;
      }
      ledger_->turnover={initial.long_today,initial.short_today};
    }
    if (!b.valid() || !orders || !events || !valid(ledger_->book[0]) || !valid(ledger_->book[1]) ||
        (rule_!=CloseRule::Explicit && rule_!=CloseRule::YesterdayFirst &&
         rule_!=CloseRule::TodayFirst && rule_!=CloseRule::NetYesterdayFirst)) {
      ledger_->frozen=true;
      return;
    }
    // Reserve alone leaves the first write to the trading thread whenever
    // a quote is already queued and the idle warm-up is skipped. Touch only
    // the configured prefix of this new book. Publish no reservation or ID.
    if (prefault_orders) {
      orders_.resize(std::min(orders,prefault_orders));
      orders_.clear();
    }
    strategies_.push_back(b.scope);
    if (!strategy_index_.insert(strategy_key(b.scope),0)) ledger_->frozen=true;
    for (const auto& scope:approved) {
      const auto& s=b.scope;
      if (scope.tenant_id!=s.tenant_id || scope.account_id!=s.account_id ||
          scope.book_id!=s.book_id || scope.venue_id!=s.venue_id ||
          scope.instrument_id!=s.instrument_id || scope.trading_day!=s.trading_day ||
          scope.venue_session_id!=s.venue_session_id || !scope.producer_id ||
          !scope.partition_key || !scope.epoch || !scope.feed_id || !scope.feed_epoch ||
          !scope.feed_partition || !strategy_index_.insert(strategy_key(scope),strategies_.size())) {
        ledger_->frozen=true;
        return;
      }
      strategies_.push_back(scope);
    }
  }
  CounterPositionRiskV1(const CounterPositionRiskV1&)=delete;
  CounterPositionRiskV1& operator=(const CounterPositionRiskV1&)=delete;

  bool matches(const Binding& b) const { return same_source(b) && authorized(b.scope); }
  bool owns(const Scope& s,Ticket t) const {
    return owned_index(s,t).has_value();
  }
  bool frozen() const { return ledger_->frozen; }
  CloseRule close_rule() const { return rule_; }
  bool conversion_pending() const { return ledger_->conversion.order!=0; }
  bool unsettled() const { return ledger_->unsettled!=0; }
  const Buckets& position(Direction d) const { return ledger_->book.at(std::size_t(d)); }

  bool can_reserve(const Scope& s,Side side,Offset offset,U lots) const {
    if (ledger_->frozen || conversion_pending() || !lots || lots>INT32_MAX || (side!=Side::Buy && side!=Side::Sell) ||
        !authorized(s) || !capabilities(binding_.vendor).supports(offset) || !compatible(rule_,offset) ||
        orders_.size()==order_index_.capacity() || lots>event_index_.capacity()-booked_)
      return false;
    if (offset==Offset::Net) {
      Ledger candidate=*ledger_;
      return project_net(candidate,side,0,lots,0);
    }
    if (offset==Offset::Open) {
      const auto& b=position(side==Side::Buy ? Direction::Long : Direction::Short);
      return lots<=UINT64_MAX-b.today-b.yesterday-b.pending_open;
    }
    const auto& b=position(side==Side::Buy ? Direction::Short : Direction::Long);
    if (offset==Offset::CloseToday) return lots<=b.available_today();
    if (offset==Offset::CloseYesterday) return lots<=b.available_yesterday();
    return offset==Offset::Close && rule_!=CloseRule::Explicit && lots<=b.available();
  }
  bool reserve(const Scope& s,U segment,U order,Side side,Offset offset,U lots,U issuer=0) {
    if (!segment || !order || !can_reserve(s,side,offset,lots)) return false;
    Reservation o{};
    o.scope=s;
    o.issuer=issuer;
    o.side=side;
    o.offset=offset;
    o.live_lots=o.lots=lots;
    o.today=offset==Offset::CloseYesterday ? 0 : lots;
    if (offset==Offset::Close) {
      const auto& b=position(o.inventory());
      o.today=rule_==CloseRule::TodayFirst ? std::min(lots,b.available_today())
                                          : lots-std::min(lots,b.available_yesterday());
    }
    o.released=lots;
    // Shared strategies can interleave sparse order IDs. Descend the index
    // once and charge inventory only after the complete key is known unique.
    if (!order_index_.insert_if({segment,order},orders_.size(),[&]() noexcept {
          return change(o,0,0) || fail();
        })) return false;
    booked_+=lots;
    orders_.push_back(o);
    track();
    return true;
  }
  // Input must have passed the protocol's external ID and order ownership
  // checks. The projection validates normalized scope, plan and event identity.
  bool apply(const Report& r) { return apply_report(r,false); }
  bool correct(const Scope& s,U segment,U order,const execution::ExecutionCorrectionV2& c) {
    return adjust(s,segment,order,c,false);
  }

private:
  // The shared owner must not book an event that the inventory projection
  // cannot represent. Preview may latch an inconsistency, but never writes
  // quantities, event identities or reservations. The same owner thread
  // performs both checks without another callback in between.
  bool apply_report(const Report& r,bool preview) {
    auto slot=order_index_.find({r.ticket.segment,r.ticket.order});
    if (!slot) return false;
    auto& o=orders_[*slot];
    const auto& f=r.fact;
    if (o.scope!=r.scope || o.issuer!=r.ticket.issuer || r.offset!=o.offset ||
        f.plan.order_id!=r.ticket.order || f.plan.side!=o.side || f.plan.lots!=o.lots ||
        !valid_memory_route_fact_v1(f,o.scope,0,f.source_sequence)) return false;
    if (o.ack && (f.plan!=o.plan || f.quote_sequence!=o.quote)) return fail();
    if (f.kind==Kind::Accepted || f.kind==Kind::Rejected) {
      const bool rejected=f.kind==Kind::Rejected;
      if (o.ack) return (o.ack==f.event_id && o.ack_seq==f.source_sequence &&
                         o.rejected==rejected) || fail();
      if (preview) return true;
      o.plan=f.plan;
      o.quote=f.quote_sequence;
      o.ack=f.event_id;
      o.ack_seq=f.source_sequence;
      o.rejected=rejected;
    } else {
      if (!o.ack || o.rejected) return false;
      if (f.kind==Kind::Fill) return fill(o,*slot,f,preview);
      if (f.kind!=Kind::Cancelled) return false;
      if (o.cancel) return (o.cancel==f.event_id && o.cancel_seq==f.source_sequence &&
          o.cancel_id==f.cancel_request_id && o.cancel_qty==f.lots) || fail();
      if (f.source_sequence<=o.last_seq || f.lots!=o.lots-o.filled || o.proof.cut) return fail();
      if (preview) return true;
      o.cancel=f.event_id;
      o.cancel_seq=f.source_sequence;
      o.cancel_id=f.cancel_request_id;
      o.cancel_qty=f.lots;
    }
    o.last_seq=f.source_sequence;
    o.last_event=f.event_id;
    return true;
  }

  // Commit only after the owner validates the independent correction
  // producer and the exact predecessor.
  bool adjust(const Scope& s,U segment,U order,const execution::ExecutionCorrectionV2& c,
              bool preview) {
    auto slot=order_index_.find({segment,order});
    if (!slot || orders_[*slot].scope!=s ||
        !execution::ExecutionCorrectionLedgerV2::valid_event(c) ||
        c.tenant_id!=s.tenant_id || c.venue_id!=s.venue_id ||
        c.target.venue_session_id!=s.venue_session_id || c.source_key.partition_key!=s.partition_key ||
        c.target_source_key.producer_id!=s.producer_id ||
        c.target_source_key.partition_key!=s.partition_key || c.target_source_key.epoch!=s.epoch)
      return false;
    auto i=event_index_.find({s.venue_session_id,0,c.target.execution_id});
    if (!i || events_[*i].target!=*slot || events_[*i].event!=c.target_source_event_id) return false;
    auto& o=orders_[*slot];
    U n{};
    Amount px{};
    if (c.replacement) {
      const auto& r=*c.replacement;
      if (r.account_id!=s.account_id || r.instrument_id!=s.instrument_id ||
          r.side!=o.side || r.order_id!=order || r.order_revision!=o.plan.order_revision ||
          !contracts::within_positive_limit_v1(o.side,o.plan.limit_price_ticks,r.price_ticks))
        return false;
      n=r.quantity_lots;
      px=r.price_ticks;
    }
    const std::array<U,3> key{s.venue_session_id,1,c.correction_id};
    const Change update{*i,c.source_event_id,c.producer_sequence,n,px,0,c.revision,
                        c.producer_id,c.source_epoch};
    if (auto prior=event_index_.find(key)) return events_[*prior]==update || fail();
    auto& original=events_[*i];
    if (original.revision!=c.predecessor_revision || original.effective>o.filled ||
        n>o.lots-(o.filled-original.effective) || booked_==event_index_.capacity())
      return fail();
    const U filled=o.filled-original.effective+n;
    const auto old_remainder=o.lots-o.filled;
    if (!change(o,filled,std::min(o.released,o.lots-filled),preview)) return fail();
    if (preview) return true;
    if (!event_index_.insert(key,events_.size())) return fail();
    // Different producers may reuse the same numeric event ID. A price-only
    // correction must also require a newer cutoff, even when lots are equal.
    if (o.proof.late_window_closed) track();
    if (conversion_pending() && original.effective!=n) ledger_->revised=true;
    o.proof.late_window_closed=false;
    if (o.terminal) {
      terminal_lots_-=old_remainder;
      o.terminal=false;
    }
    original.revision=c.revision;
    original.effective=n;
    o.last_event=c.source_event_id;
    ++booked_;
    events_.push_back(update);
    return true;
  }

public:
  bool confirm(const Scope& s,U segment,U order,Finality proof) {
    auto* o=lookup(s,segment,order);
    if (!o || ledger_->frozen || (!o->cancel && !o->rejected && !o->was_full) ||
        !proof.absent || !proof.late_window_closed || proof.last_event!=o->last_event ||
        proof.filled!=o->filled || proof.cut<o->last_seq) return false;
    if (o->proof==proof) return true;
    if (proof.cut<=o->proof.cut || !change(*o,o->filled,o->lots-o->filled)) return false;
    if (!o->proof.late_window_closed) untrack();
    o->proof=proof;
    return true;
  }

  // Cold, externally authorized day transition. Existing order identities,
  // pending holds and execution evidence survive. Old-day fills update the
  // prior inventory only, even if they arrive after another rollover.
  bool rollover(const Binding& next) {
    if (ledger_->frozen || !next.valid() || !same_source(next) ||
        next.scope.trading_day<=binding_.scope.trading_day) return false;
    auto expected=binding_.scope;
    expected.trading_day=next.scope.trading_day;
    expected.venue_session_id=next.scope.venue_session_id;
    if (expected!=next.scope) return false;
    ledger_->advance(next.scope.trading_day);
    for (auto& s:strategies_) {
      s.trading_day=expected.trading_day;
      s.venue_session_id=expected.venue_session_id;
    }
    binding_.scope=expected;
    return true;
  }
};

} // namespace gtrader::execution_projection::counter

#pragma once

#include <gtrader/execution_projection/counter_evidence_v1.hpp>
#include <gtrader/execution_projection/tap_trader_mode_v1.hpp>
#include <gtrader/runtime/replay_snapshot_v1.hpp>
#include <map>
#include <numeric>
#include <set>
#include <string>
#include <tuple>

namespace gtrader::execution_projection::counter {

// Cold comparison only. No owner, gateway, permission, ticket issuer or
// callback is retained. The expected view is visible only to compare().
class CounterReplayV1 final {
  friend class CounterCheckpointV1;
  using Action=CounterActionV1;
  using Origin=CounterOriginV1;
  using Event=CounterEventV1;
  using Risk=CounterPositionRiskV1;
  using Rule=Risk::CloseRule;
  using Key=std::array<U,2>;
  using Triple=std::array<U,3>;
  using NativeState=gtrader::execution_projection::counter::State;
  using NoticeKey=std::tuple<U,U,std::string>; // segment, bound route, native id
  struct Totals {
    __int128_t quantity{},notional{};
    U filled{};
    bool operator==(const Totals&) const=default;
  };
  struct Wallet {
    U opening{},margin{},fee{},admitted{},filled{},base{};
    bool operator==(const Wallet&) const=default;
  };
  struct Contract {
    Risk::Initial initial{};
    Risk::Buckets longs{},shorts{};
    U buys{},sells{};
    // Net positions use effective volume since the day boundary, including
    // today's opening inventory. Outstanding buys and sells are independent.
    U day_buys{},day_sells{},pending_buys{},pending_sells{};
    U unfinalized{};
    Key conversion{};
    bool release(Key key) {
      if (!unfinalized) return false;
      --unfinalized;
      if (conversion==key) conversion={};
      return true;
    }
    bool operator==(const Contract&) const=default;
  };
  struct Stream {
    Scope scope{};
    Vendor vendor{};
    U producer{},epoch{},reports{},last_event{},changes{},connection{};
    bool disconnected{};
    bool operator==(const Stream&) const=default;
  };
  struct OrderNotices {
    Id system;
    char server{};
    int front{},session{};
    U highest{},cancelled_at{};
    bool seen{},accepted{},rejected{},cancelled{};
    bool operator==(const OrderNotices&) const=default;
  };
  struct TradeNotices {
    Id reference,system;
    char server{};
    Side side{};
    Offset offset{};
    U lots{},cumulative{};
    Amount ticks{};
    U deliveries{};
    bool booked{};
    bool operator==(const TradeNotices&) const=default;
  };
  struct Order {
    U route{},day{},lots{},today{},filled{},protected_end{},notional_ticks{};
    U last_event{},last_sequence{},cancel{},highest{},cancelled_at{};
    Id live_reference,pending_reference,native_system;
    U live_lots{},amend_revision{1},pending_amend{},pending_lots{};
    Amount live_limit{},pending_limit{};
    bool uncertain{},amend_allowed{},amend_seen{};
    OrderNotices raw{};
    Side side{};
    Offset offset{};
    Amount limit{};
    Id reference,system;
    char server{};
    bool prior_first{},rejected{},cancelled{},was_full{},withdrawn{};
    Risk::Finality proof{};
    bool terminal{};
    bool operator==(const Order&) const=default;
  };
  struct Fill {
    U order{};
    Id execution;
    U original{},effective{},revision{};
    Amount price{},effective_price{},limit{};
    bool operator==(const Fill&) const=default;
  };

public:
  // All keys are logical identities. In particular, the same external
  // reference in a different session cannot consume a prior reservation.
  struct State {
    U day{},segment{},retired_through{},consumer{};
    // Nonempty only inside a batch of receipt keys followed by market marks.
    // A partial batch is never a complete cut, even at a record boundary.
    std::vector<CounterEventV1> pending;
    CounterViewV1 view{};
    std::map<U,Wallet> accounts;
    std::map<Triple,Contract> contracts;
    // Re-marking uses all confirmed fills, even after their segment-scoped
    // deduplication keys have been retired.
    std::map<Triple,Totals> settled;
    std::map<Key,Stream> routes;
    std::map<Key,Order> orders;
    std::map<Triple,Fill> fills;
    std::set<Key> commands,events;
    std::set<std::tuple<U,Vendor,U,U,U>> actions;
    std::map<std::tuple<U,Vendor,U,U,std::string>,U> execution_routes;
    std::set<Triple> change_events;
    std::set<std::array<U,4>> corrections;
    std::map<NoticeKey,U> references;
    std::map<NoticeKey,TradeNotices> trades;
    std::map<NoticeKey,std::pair<U,U>> reports;
    bool unresolved{};
    std::set<U> unresolved_accounts;
    void mark_unresolved(U account) {
      unresolved=true;
      unresolved_accounts.insert(account);
    }
    bool unresolved_for(U account) const {
      return account ? unresolved_accounts.contains(account) : unresolved;
    }
    std::set<std::array<U,4>> sources;
    std::set<std::tuple<U,Vendor,U,U,Action,char,std::string>> native;
    // Delayed trades and cumulative statuses may precede the booking.
    // Verify the completed cut, never require adjacency of the two rows.
    bool notices_matched(U account=0,U through=UINT64_MAX) const {
      if (unresolved_for(account) || (through==UINT64_MAX && !pending.empty())) return false;
      for (const auto& [key,t]:trades) {
        if (std::get<0>(key)>through) continue;
        if (account && routes.at({std::get<0>(key),std::get<1>(key)}).scope.account_id!=account)
          continue;
        if (!t.booked || !t.deliveries) return false;
      }
      for (const auto& [key,o]:orders) {
        if (key[0]>through || !o.reference || (account && routes.at({key[0],o.route}).scope.account_id!=account)) continue;
        const auto& n=o.raw;
        if (o.pending_amend || !n.seen || (!n.accepted && !n.rejected) || n.rejected!=o.rejected ||
            n.accepted==o.rejected || n.system!=o.system || n.server!=o.server ||
            n.highest>o.highest || n.cancelled!=o.cancelled || n.cancelled_at!=o.cancelled_at ||
            (o.cancel && !o.cancelled && !o.was_full && !o.rejected)) return false;
      }
      return true;
    }
    bool operator==(const State&) const=default;
  };

private:
  State state_;
  const U revision_;
  static Triple instrument(const Scope& s) { return {s.account_id,s.venue_id,s.instrument_id}; }
  static bool valid(const Risk::Buckets& b) {
    return b.frozen_today<=b.today && b.frozen_yesterday<=b.yesterday &&
        b.today<=UINT64_MAX-b.yesterday && b.pending_open<=UINT64_MAX-b.today-b.yesterday;
  }
  static void rollover(Risk::Buckets& b) {
    b.yesterday+=b.today;
    b.frozen_yesterday+=b.frozen_today;
    b.today=b.frozen_today=0;
  }
  bool bind(const Event& e) {
    const auto& s=e.scope;
    const auto& n=e.initial;
    const bool net=n.close_rule==Rule::NetYesterdayFirst;
    if (net && (e.vendor!=Vendor::Tap || ((n.long_today || n.long_yesterday) &&
        (n.short_today || n.short_yesterday)))) return false;
    if (e.origin!=Origin::Owner || e.segment<state_.segment || e.day<state_.day ||
        (e.segment==state_.segment && e.day!=state_.day) || e.day!=s.trading_day ||
        e.day>99991231 || !contracts::TradingDayV1{1,1,std::uint32_t(e.day)}.valid() ||
        !s.account_id || !s.venue_id || !s.instrument_id || !s.venue_session_id || !s.book_id ||
        !s.producer_id || !s.partition_key || !s.epoch || !s.feed_id || !s.feed_epoch ||
        !s.feed_partition || !e.margin || e.vendor>Vendor::Fix || !e.producer || !e.epoch ||
        !state_.sources.insert({e.segment,s.producer_id,s.partition_key,s.epoch}).second ||
        !state_.sources.insert({e.segment,e.producer,s.partition_key,e.epoch}).second ||
        (n.close_rule!=Rule::Explicit && n.close_rule!=Rule::TodayFirst &&
         n.close_rule!=Rule::YesterdayFirst && !net)) return false;
    if (e.day!=state_.day) {
      for (auto& [key,c]:state_.contracts) {
        rollover(c.longs);
        rollover(c.shorts);
        c.day_buys=c.day_sells=0;
      }
      state_.day=e.day;
    }
    state_.segment=e.segment;
    auto& w=state_.accounts.try_emplace(s.account_id,Wallet{e.opening,e.margin,e.fee,0,0,e.opening}).first->second;
    auto& c=state_.contracts.try_emplace(instrument(s),Contract{
        n,{n.long_today,n.long_yesterday},{n.short_today,n.short_yesterday},
        0,0,net ? n.long_today : 0,net ? n.short_today : 0}).first->second;
    return w.opening==e.opening && w.margin==e.margin && w.fee==e.fee &&
        c.initial==n && valid(c.longs) && valid(c.shorts) &&
        state_.routes.emplace(Key{e.segment,e.route},Stream{s,e.vendor,e.producer,e.epoch}).second;
  }

  // Protect a prefix of the original reservation. A proved release removes
  // just its suffix. Fills occupy the start of the still-protected prefix.
  struct Split { U today,prior; };
  Split split(const Order& o,U prefix) const {
    if (o.day!=state_.day) return {0,prefix};
    const U today=o.prior_first ? prefix-std::min(prefix,o.lots-o.today) : std::min(prefix,o.today);
    return {today,prefix-today};
  }
  static bool adjust(U& total,U before,U after) {
    if (before>after) {
      if (total<before-after) return false;
      total-=before-after;
    } else {
      if (total>UINT64_MAX-(after-before)) return false;
      total+=after-before;
    }
    return true;
  }
  static Risk::Buckets& buckets(Contract& c,const Order& o) {
    return (o.side==Side::Buy)==(o.offset==Offset::Open) ? c.longs : c.shorts;
  }
  // Reconstruct from the opening balance and all effective executions.
  // Do not infer a fixed per-order close prefix from a TAP N notification.
  bool net_update(Contract& c,const Order& o,U filled,U end) const {
    const bool buy=o.side==Side::Buy;
    if (!adjust(buy ? c.pending_buys : c.pending_sells,o.protected_end-o.filled,end-filled) ||
        (o.day==state_.day && !adjust(buy ? c.day_buys : c.day_sells,o.filled,filled)))
      return false;
    if (c.day_buys>UINT64_MAX-c.pending_buys || c.day_sells>UINT64_MAX-c.pending_sells)
      return false;
    const auto& n=c.initial;
    const __int128_t net=__int128_t(n.long_today)+n.long_yesterday-n.short_today-
        n.short_yesterday+c.buys-c.sells;
    if (net>UINT64_MAX || net< -__int128_t(UINT64_MAX)) return false;
    const auto project=[](Risk::Buckets& b,U lots,U today,U opposing) {
      b.today=std::min(lots,today);
      b.yesterday=lots-b.today;
      b.frozen_yesterday=std::min(b.yesterday,opposing);
      b.frozen_today=std::min(b.today,opposing-b.frozen_yesterday);
      return opposing-b.frozen_yesterday-b.frozen_today;
    };
    c.shorts.pending_open=project(c.longs,net>0 ? U(net) : 0,c.day_buys,c.pending_sells);
    c.longs.pending_open=project(c.shorts,net<0 ? U(-net) : 0,c.day_sells,c.pending_buys);
    return valid(c.longs) && valid(c.shorts);
  }
  bool gross_update(Contract& c,const Order& o,U filled,U end) const {
    auto& b=buckets(c,o);
    auto old=split(o,o.filled),next=split(o,filled);
    if (o.offset==Offset::Open) {
      if (!adjust(b.today,old.today,next.today) || !adjust(b.yesterday,old.prior,next.prior) ||
          !adjust(b.pending_open,o.protected_end-o.filled,end-filled)) return false;
    } else {
      auto from=split(o,o.protected_end),to=split(o,end);
      if (!adjust(b.today,next.today,old.today) || !adjust(b.yesterday,next.prior,old.prior) ||
          !adjust(b.frozen_today,from.today-old.today,to.today-next.today) ||
          !adjust(b.frozen_yesterday,from.prior-old.prior,to.prior-next.prior)) return false;
    }
    return valid(b);
  }
  bool update(const Event& e,Order& o,U filled,U end) {
    if (filled>end || end>o.lots) return false;
    auto& c=state_.contracts.at(instrument(e.scope));
    auto& w=state_.accounts.at(e.scope.account_id);
    if (!adjust(w.filled,o.filled,filled) || w.filled>w.admitted ||
        !adjust(o.side==Side::Buy ? c.buys : c.sells,o.filled,filled)) return false;
    if (o.offset==Offset::Net) {
      if (!net_update(c,o,filled,end)) return false;
    } else if (!gross_update(c,o,filled,end)) return false;
    o.highest=std::max(o.highest,filled);
    o.filled=filled;
    o.protected_end=end;
    o.was_full|=o.live_lots && filled==o.live_lots;
    return true;
  }
  // CJV1 Reserve reuses reference for the trader, state for its mode,
  // target for its requested effect and native_state for the product mode.
  // Recheck the conversion against the book before applying this hold.
  static bool trader_intent(const Event& e,const Contract& c) {
    if (!e.reference) return !e.state && !e.target && !e.native_state; // legacy
    if (e.vendor!=Vendor::Tap || e.target>U(Offset::Net)) return false;
    const bool net=e.native_state=='N';
    if (net) {
      if (e.offset!=Offset::Net) return false;
    } else if ((e.native_state!='C' && e.native_state!='T') ||
               (e.offset!=Offset::Open && e.offset!=Offset::Close &&
                !(e.native_state=='T' && e.offset==Offset::CloseToday))) return false;

    const auto& against=e.side==Side::Buy ? c.shorts : c.longs;
    if (e.native_state=='T' && e.offset==Offset::Close &&
        (c.initial.close_rule!=Rule::YesterdayFirst || against.available_yesterday()<e.lots))
      return false;
    using Mode=TapTraderModeV1::Mode;
    const Offset intent=Offset(e.target);
    switch (Mode(e.state)) {
      case Mode::FollowProduct: return intent==e.offset;
      case Mode::Net:
        if (intent!=Offset::Net) return false;
        break;
      case Mode::OpenClose:
        if (intent!=Offset::Open && intent!=Offset::Close && intent!=Offset::CloseToday) return false;
        break;
      default: return false;
    }
    if (net==(intent==Offset::Net)) return intent==e.offset;

    // Cross-mode conversion must fit one native order on an unambiguous book.
    const auto held=[](const Risk::Buckets& b) {
      return b.pending_open || b.frozen_today || b.frozen_yesterday;
    };
    if (held(c.longs) || held(c.shorts) || (c.longs.available() && c.shorts.available())) return false;
    const Offset effect=net ? intent : e.offset;
    if (!against.available()) return effect==Offset::Open;
    if (against.available()<e.lots) return false;
    if (net) return intent==Offset::Close || (intent==Offset::CloseToday && !against.yesterday);
    if (e.native_state=='T' && !against.yesterday) return e.offset==Offset::CloseToday;
    return e.offset==Offset::Close && c.initial.close_rule!=Rule::Explicit;
  }
  bool reserve(const Event& e) {
    if (e.segment!=state_.segment || e.origin!=Origin::Owner || !e.lots || e.lots>INT32_MAX ||
        (e.side!=Side::Buy && e.side!=Side::Sell) || !capabilities(e.vendor).supports(e.offset))
      return false;
    auto& c=state_.contracts.at(instrument(e.scope));
    if ((c.initial.close_rule==Rule::NetYesterdayFirst)!=(e.offset==Offset::Net) ||
        c.conversion[1] || !trader_intent(e,c)) return false;
    if (e.reference && e.target!=U(e.offset)) {
      if (c.unfinalized) return false;
      c.conversion={e.segment,e.order};
    }
    if (!adjust(c.unfinalized,0,1)) return false;
    auto& w=state_.accounts.at(e.scope.account_id);
    if (!adjust(w.admitted,0,e.lots) || w.admitted>w.base/w.margin ||
        (w.fee && w.admitted>(w.base-w.admitted*w.margin)/w.fee)) return false;
    auto [it,inserted]=state_.orders.try_emplace(Key{e.segment,e.order});
    if (!inserted) return false;
    auto& o=it->second;
    o.route=e.route;
    o.day=e.day;
    o.side=e.side;
    o.offset=e.offset;
    o.lots=e.lots;
    o.today=e.offset==Offset::CloseYesterday ? 0 : e.lots;
    if (e.offset==Offset::Close) {
      const auto& b=buckets(c,o);
      if (c.initial.close_rule==Rule::Explicit) return false;
      o.prior_first=c.initial.close_rule==Rule::YesterdayFirst;
      o.today=o.prior_first ? e.lots-std::min(e.lots,b.available_yesterday())
                            : std::min(e.lots,b.available_today());
    }
    return update(e,o,0,e.lots);
  }
  bool claim(const Event& e,Action kind,const Id& id,char server=0) {
    return id && state_.native.emplace(e.segment,e.vendor,e.scope.account_id,
        e.scope.venue_session_id,kind,server,id.view()).second;
  }
  bool trade(const Event& e,Order& o,Fill& f) {
    if (f.effective>o.filled || e.lots>o.live_lots-(o.filled-f.effective) ||
        (e.lots ? !contracts::within_positive_limit_v1(o.side,f.limit,e.ticks) ||
                   e.lots>UINT64_MAX/U(e.ticks) : e.ticks!=0)) return false;
    auto filled=o.filled-f.effective+e.lots;
    if (!adjust(o.notional_ticks,f.effective*U(f.effective_price),e.lots*U(e.ticks)) ||
        !update(e,o,filled,std::max(o.protected_end,filled))) return false;
    f.effective=e.lots;
    f.effective_price=e.ticks;
    f.revision=e.revision;
    o.last_event=e.event;
    return true;
  }
  bool correct(const Event& e,Order& o,Stream& stream) {
    auto it=state_.fills.find({e.segment,e.route,e.target});
    if (it==state_.fills.end() || it->second.order!=e.order || it->second.execution!=e.execution ||
        !e.correction || !e.producer || !e.epoch || !e.event || !e.revision ||
        e.predecessor!=it->second.revision || e.revision!=e.predecessor+1 ||
        e.sequence!=stream.changes+1 ||
        !state_.corrections.insert({e.segment,e.scope.venue_id,e.scope.venue_session_id,e.correction}).second ||
        !state_.change_events.insert({e.segment,e.route,e.event}).second) return false;
    ++stream.changes;
    if (o.proof.late_window_closed &&
        !adjust(state_.contracts.at(instrument(e.scope)).unfinalized,0,1)) return false;
    o.proof.late_window_closed=false;
    o.terminal=false;
    return stream.producer==e.producer && stream.epoch==e.epoch && trade(e,o,it->second);
  }
  // A notice can be duplicated after a correction. Compare it against the
  // first unmodified booking, never against the later effective economics.
  bool execution_route(const Event& e) {
    if (e.vendor!=Vendor::Fix || !e.execution) return true;
    auto key=std::tuple{e.segment,e.vendor,e.scope.account_id,e.scope.venue_session_id,
                        std::string(e.execution.view())};
    return state_.execution_routes.try_emplace(key,e.route).first->second==e.route;
  }
  bool unique_action(const Event& e,U id) {
    return state_.actions.emplace(e.segment,e.vendor,e.scope.account_id,e.scope.venue_session_id,id).second;
  }
  bool trade_notice(const Event& e,U cumulative) {
    if (!execution_route(e)) return false;
    if (!e.system || !e.execution || (!e.reference && e.vendor!=Vendor::Tap)) return false;
    NoticeKey key{e.segment,e.route,e.execution.view()};
    if (state_.reports.contains(key)) return false;
    auto [it,first]=state_.trades.try_emplace(key,TradeNotices{
        e.reference,e.system,e.server,e.side,e.offset,e.lots,cumulative,e.ticks});
    auto& t=it->second;
    if (!first && (t.system!=e.system || t.server!=e.server || t.side!=e.side ||
        t.offset!=e.offset || t.lots!=e.lots || t.ticks!=e.ticks ||
        (t.reference && e.reference && t.reference!=e.reference) ||
        t.cumulative!=cumulative)) return false;
    if (!t.reference) t.reference=e.reference;
    if (e.action==Action::Fill) return !std::exchange(t.booked,true);
    ++t.deliveries;
    return true;
  }
  bool order_notice(const Event& e) {
    if (!execution_route(e)) return false;
    auto it=state_.references.find(NoticeKey{e.segment,e.route,e.reference.view()});
    if (it==state_.references.end()) return false;
    auto& o=state_.orders.at({e.segment,it->second});
    auto& n=o.raw;
    if (e.reference!=o.live_reference || e.side!=o.side || e.offset!=o.offset || e.lots!=o.live_lots || e.ticks!=o.live_limit ||
        e.cumulative>o.live_lots || (e.cancel && e.cancel!=o.cancel) ||
        (n.system && (n.system!=e.system || n.server!=e.server)) ||
        (n.seen && (n.front!=e.front || n.session!=e.session))) return false;
    if (e.execution) {
      // FIX status and trade reports share one ExecID namespace.
      NoticeKey key{e.segment,e.route,e.execution.view()};
      const auto identity=std::pair{it->second,e.state};
      if (state_.trades.contains(key) || state_.reports.try_emplace(key,identity).first->second!=identity)
        return false;
    }
    n.seen=true;
    n.system=e.system;
    n.server=e.server;
    n.front=e.front;
    n.session=e.session;
    n.highest=std::max(n.highest,e.cumulative);
    switch (NativeState(e.state)) {
      case NativeState::Pending: return !e.cumulative;
      case NativeState::Working: n.accepted=true; return e.system && !e.cumulative;
      case NativeState::Rejected: n.rejected=true; return !e.cumulative;
      case NativeState::Partial: return e.system && e.cumulative && e.cumulative<o.live_lots;
      case NativeState::Filled: return e.system && e.cumulative==o.live_lots;
      case NativeState::CancelPending: return e.system && o.cancel && e.cumulative<o.live_lots;
      case NativeState::Cancelled:
        if (n.cancelled && n.cancelled_at!=e.cumulative) return false;
        n.cancelled=true;
        n.cancelled_at=e.cumulative;
        return e.system && o.cancel && e.cumulative<o.live_lots;
      default: return false;
    }
  }
  bool report(const Event& e,Order& o,Stream& stream) {
    if (!o.reference || o.live_reference!=e.reference || !e.event || e.sequence!=stream.reports+2 ||
        (stream.reports && e.event!=stream.last_event+1) ||
        !state_.events.insert({e.segment,e.event}).second) return false;
    ++stream.reports;
    stream.last_event=o.last_event=e.event;
    o.last_sequence=e.sequence;
    if (e.action==Action::Accepted || e.action==Action::Rejected) {
      if (o.system || o.rejected || (e.action==Action::Accepted && !e.system) ||
          (e.system && !claim(e,Action::Accepted,e.system,e.server))) return false;
      o.system=e.system;
      o.server=e.server;
      o.rejected=e.action==Action::Rejected;
      return true;
    }
    if (!o.system || e.system!=o.system || e.server!=o.server || o.rejected || o.proof.cut ||
        !e.lots || e.lots>o.lots-o.filled) return false;
    if (e.action==Action::Cancelled) {
      if (o.cancelled || !o.cancel || e.cancel!=o.cancel || e.lots!=o.lots-o.filled) return false;
      o.cancelled=true;
      o.cancelled_at=o.filled;
      return true;
    }
    if (e.action!=Action::Fill || !contracts::within_positive_limit_v1(o.side,o.live_limit,e.ticks) ||
        e.revision || !claim(e,Action::Fill,e.execution)) return false;
    auto [it,inserted]=state_.fills.emplace(Triple{e.segment,e.route,e.event},
                                          Fill{e.order,e.execution,e.lots,0,0,e.ticks,0,o.live_limit});
    if (!inserted || !trade(e,o,it->second)) return false;
    if (!trade_notice(e,e.vendor==Vendor::Fix ? o.filled : 0)) state_.mark_unresolved(e.scope.account_id);
    return true;
  }
  bool amend(const Event& e,Order& o) {
    if (!o.amend_allowed || !o.system || o.rejected || o.cancel || o.proof.cut || !e.request || !e.reference ||
        e.system!=o.system || e.server!=o.server || e.revision!=o.amend_revision) return false;
    if (e.action==Action::Amend) {
      const bool rename=e.vendor==Vendor::Fix || e.vendor==Vendor::Cqg;
      if (e.origin!=Origin::Owner || e.segment!=state_.segment || !capabilities(e.vendor).amend ||
          o.was_full || o.pending_amend || e.cumulative!=o.filled || e.lots<=o.filled ||
          e.lots>o.lots || e.ticks>1000000000 ||
          !contracts::within_positive_limit_v1(o.side,o.limit,e.ticks) ||
          (e.lots==o.live_lots && e.ticks==o.live_limit) ||
          rename!=(e.reference!=o.live_reference) ||
          !unique_action(e,e.request) ||
          (rename && !claim(e,Action::Submit,e.reference))) return false;
      o.amend_seen=false;
      o.pending_amend=e.request;
      o.pending_reference=e.reference;
      o.pending_lots=e.lots;
      o.pending_limit=e.ticks;
      return true;
    }
    if (e.request!=o.pending_amend || e.reference!=o.pending_reference ||
        e.state>U(AmendState::Rejected) ||
        (e.origin!=Origin::Push && !(e.origin==Origin::Owner && !e.state))) return false;
    if (e.vendor==Vendor::Fix &&
        (e.state==U(AmendState::Accepted) || e.state==U(AmendState::Pending))!=bool(e.execution))
      return false;
    if (!execution_route(e) || (e.state==U(AmendState::Rejected))!=bool(e.target) ||
        ((e.state==U(AmendState::Pending) || e.state==U(AmendState::Rejected)) &&
         (e.cumulative!=o.filled || (e.lots ? e.lots!=o.live_lots || e.ticks!=o.live_limit :
             e.vendor!=Vendor::Fix || e.state!=U(AmendState::Rejected))))) return false;
    if (e.vendor==Vendor::Cqg) {
      if (e.state==U(AmendState::Accepted)) {
        if (!claim(e,Action::Accepted,e.execution)) return false;
        o.native_system=e.execution;
      } else if (e.execution!=o.native_system) return false;
    } else if (e.execution) {
      NoticeKey key{e.segment,e.route,e.execution.view()};
      if (state_.trades.contains(key) ||
          !state_.reports.emplace(key,std::pair{e.order,16+e.state}).second) return false;
    }
    switch (AmendState(e.state)) {
      case AmendState::Unknown: return !std::exchange(o.uncertain,true);
      case AmendState::Pending: return !std::exchange(o.amend_seen,true);
      case AmendState::Accepted:
        if (o.was_full || e.cumulative!=o.filled || e.lots<=o.filled ||
            e.lots!=o.pending_lots || e.ticks!=o.pending_limit || e.target) return false;
        o.live_reference=e.reference;
        o.live_lots=e.lots;
        o.live_limit=e.ticks;
        ++o.amend_revision;
        state_.references.emplace(NoticeKey{e.segment,e.route,e.reference.view()},e.order);
        break;
      case AmendState::Rejected: break;
    }
    o.pending_amend=o.pending_lots=0;
    o.pending_reference={};
    o.pending_limit=0;
    o.uncertain=false;
    return true;
  }
  bool transition(const Event& e,Stream& stream) {
    if ((e.action==Action::QueryEvidence)!=(e.origin==Origin::Query)) return false;
    switch (e.action) {
      case Action::QueryEvidence: return true;
      case Action::OrderNotice: case Action::TradeNotice:
        if (e.origin!=Origin::Push) return false;
        if (stream.disconnected || !e.connection || e.connection!=stream.connection ||
            !(e.action==Action::OrderNotice ? order_notice(e) : trade_notice(e,e.cumulative)))
          state_.mark_unresolved(e.scope.account_id);
        return true;
      case Action::Failure: case Action::Isolated:
        state_.mark_unresolved(e.scope.account_id);
        return true;
      case Action::Disconnected:
        if (e.origin!=Origin::Owner) return false;
        stream.disconnected=true;
        return true;
      default: break;
    }
    // A re-login on a retired adapter permits queries only.
    if (!e.order || !e.connection || stream.disconnected ||
        (stream.connection && stream.connection!=e.connection)) return false;
    if (e.action==Action::Reserve) {
      stream.connection=e.connection;
      return reserve(e);
    }
    auto it=state_.orders.find({e.segment,e.order});
    if (it==state_.orders.end() || it->second.route!=e.route) return false;
    auto& o=it->second;
    if (o.withdrawn || (o.offset==Offset::Net && (e.side!=o.side || e.offset!=Offset::Net)))
      return false;
    if ((e.side!=Side{} && e.side!=o.side) || (e.offset!=Offset::Unknown && e.offset!=o.offset))
      return false;
    switch (e.action) {
      case Action::Withdraw: {
        if (e.origin!=Origin::Owner || o.reference || o.filled || e.lots!=o.lots ||
            !update(e,o,0,0)) return false;
        if (!state_.contracts.at(instrument(e.scope)).release({e.segment,e.order})) return false;
        o.withdrawn=true;
        return adjust(state_.accounts.at(e.scope.account_id).admitted,o.lots,0);
      }
      case Action::Submit:
        if (e.origin!=Origin::Owner || e.segment!=state_.segment || o.reference ||
            e.lots!=o.lots || e.ticks<=0 || !e.event || !claim(e,Action::Submit,e.reference) ||
            !state_.commands.insert({e.segment,e.event}).second) return false;
        state_.references.emplace(NoticeKey{e.segment,e.route,e.reference.view()},e.order);
        if (e.state>1) return false;
        o.amend_allowed=e.state==1;
        o.live_reference=o.reference=e.reference;
        o.live_lots=o.lots;
        o.live_limit=e.ticks;
        o.limit=e.ticks;
        return true;
      case Action::Amend: case Action::AmendNotice: return amend(e,o);
      case Action::Cancel:
        if (e.origin!=Origin::Owner || !e.cancel || !o.reference || o.cancel ||
            o.rejected || o.pending_amend || o.was_full || !unique_action(e,e.cancel) ||
            !state_.commands.insert({e.segment,e.cancel}).second)
          return false;
        o.cancel=e.cancel;
        return true;
      case Action::Final: {
        const auto& p=e.finality;
        if (e.origin!=Origin::Owner || o.pending_amend || (!o.rejected && !o.cancelled && !o.was_full) ||
            !p.absent || !p.late_window_closed || p.filled!=o.filled ||
            p.last_event!=o.last_event || p.cut<o.last_sequence) return false;
        if (e.state>1 || (e.state && (e.reference!=o.live_reference || e.system!=o.system ||
            e.server!=o.server || e.execution!=o.native_system || e.revision!=o.amend_revision ||
            e.lots!=o.live_lots || e.ticks!=o.live_limit))) return false;
        if (p!=o.proof) {
          if (p.cut<=o.proof.cut || !update(e,o,o.filled,o.filled)) return false;
          if (!o.proof.late_window_closed &&
              !state_.contracts.at(instrument(e.scope)).release({e.segment,e.order})) return false;
          o.proof=p;
        }
        if (e.state) o.terminal=true;
        return true;
      }
      case Action::Correct: return e.origin==Origin::Push && correct(e,o,stream);
      case Action::Accepted: case Action::Rejected: case Action::Cancelled:
      case Action::Fill: return e.origin==Origin::Push && report(e,o,stream);
      default: return false;
    }
  }
  // All prior effective fills are available in the cold audit domain.
  // Recompute marked P&L from signed quantities and execution notionals,
  // independently of the live FIFO book, then compare the post-cut base.
  static bool mark(const Event& row,const Totals& t,__int128_t& equity,U margin,U fee) {
    __int128_t amount;
    if (__builtin_mul_overflow(t.quantity,__int128_t(row.ticks),&amount) ||
        __builtin_sub_overflow(amount,t.notional,&amount)) return false;
    // Cancel all decimal divisors before multiplying the three factors.
    // No rounding of account money is permitted at this boundary.
    std::array factors{row.margin,row.fee,row.lots};
    for (U n=9;n<row.state;++n) {
      U divisor=10;
      for (auto& f:factors) {
        const U d=std::gcd(f,divisor);
        f/=d;
        divisor/=d;
      }
      if (amount%divisor) return false;
      amount/=divisor;
    }
    for (U f:factors) if (__builtin_mul_overflow(amount,f,&amount)) return false;
    for (U n=row.state;n<9;++n) if (__builtin_mul_overflow(amount,10,&amount)) return false;
    if (t.quantity>INT64_MAX || t.quantity< -INT64_MAX) return false;
    const auto collateral=(t.quantity<0 ? -t.quantity : t.quantity)*margin;
    const auto costs=__uint128_t(t.filled)*fee;
    return costs<=INT64_MAX && !__builtin_add_overflow(equity,amount,&equity) &&
        !__builtin_sub_overflow(equity,collateral,&equity) &&
        !__builtin_sub_overflow(equity,__int128_t(costs),&equity);
  }
  bool replace(U through,U count) {
    if (!state_.notices_matched(0,through)) return false;
    auto totals=state_.settled;
    auto wallets=state_.accounts;
    for (const auto& [key,o]:state_.orders) {
      if (key[0]>through || o.withdrawn) continue;
      if (!o.reference || (o.filled!=o.lots &&
          (!o.terminal || !o.proof.cut || o.proof.filled!=o.filled || o.proof.last_event!=o.last_event))) return false;
      const auto& s=state_.routes.at({key[0],o.route}).scope;
      auto& c=state_.contracts.at(instrument(s));
      if (c.conversion==key || (!o.proof.late_window_closed && !c.release(key))) return false;
      auto& t=totals[instrument(s)];
      const __int128_t sign=o.side==Side::Buy ? 1 : -1;
      if (!adjust(t.filled,0,o.filled) ||
          __builtin_add_overflow(t.quantity,sign*o.filled,&t.quantity) ||
          __builtin_add_overflow(t.notional,sign*o.notional_ticks,&t.notional)) return false;
      if (key[0]>state_.retired_through) {
        auto& w=wallets.at(s.account_id);
        if (!adjust(w.admitted,o.lots,0) || !adjust(w.filled,o.filled,0)) return false;
      }
    }
    std::map<Triple,const Event*> instruments;
    std::map<U,__int128_t> equity;
    for (const auto& [id,w]:wallets) equity[id]=w.opening;
    for (const auto& row:std::span(state_.pending).subspan(count)) {
      const auto k=instrument(row.scope);
      auto& w=wallets.at(k[0]);
      const auto [at,inserted]=instruments.emplace(k,&row);
      if (!inserted) {
        const auto& prior=*at->second;
        if (prior.ticks!=row.ticks || prior.margin!=row.margin || prior.fee!=row.fee ||
            prior.lots!=row.lots || prior.state!=row.state || prior.revision!=row.revision)
          return false;
      } else if (!mark(row,totals[k],equity.at(k[0]),w.margin,w.fee)) return false;
    }
    if (instruments.size()!=state_.contracts.size()) return false;
    for (const auto& row:std::span(state_.pending).subspan(count)) {
      const auto id=row.scope.account_id;
      const auto amount=equity.at(id);
      if (amount<INT64_MIN || amount>INT64_MAX || row.opening!=(amount>0 ? U(amount) : 0))
        return false;
      auto& w=wallets.at(id);
      w.base=row.opening;
      if (w.filled>w.admitted || w.admitted>w.base/w.margin ||
          (w.fee && w.admitted>(w.base-w.admitted*w.margin)/w.fee)) return false;
    }
    // All these indices sort first by segment. apply() rejects every
    // subsequent event at or below the watermark, including duplicates.
    // Keep live reservations, unresolved accounts, and contract buckets.
    const auto discard=[through](auto& index) {
      auto last=index.begin();
      for (;last!=index.end();++last) {
        if constexpr (requires {last->first;}) {
          if (std::get<0>(last->first)>through) break;
        } else if (std::get<0>(*last)>through) break;
      }
      index.erase(index.begin(),last);
    };
    discard(state_.orders);discard(state_.fills);discard(state_.routes);
    discard(state_.commands);discard(state_.events);discard(state_.actions);
    discard(state_.execution_routes);discard(state_.change_events);discard(state_.corrections);
    discard(state_.references);discard(state_.trades);discard(state_.reports);
    discard(state_.sources);discard(state_.native);
    state_.settled.swap(totals);
    state_.accounts.swap(wallets);
    state_.retired_through=through;
    state_.consumer=state_.pending.front().request;
    state_.pending.clear();
    return true;
  }
  bool checkpoint(const Event& e) {
    const auto it=state_.routes.find({e.segment,e.route});
    auto& batch=state_.pending;
    if (it==state_.routes.end() || it->second.scope!=e.scope || it->second.vendor!=e.vendor ||
        e.origin!=Origin::Owner || e.day!=state_.day || !e.request || e.connection || e.order ||
        !e.published || !e.sequence || e.target>=state_.segment ||
        (state_.consumer && state_.consumer!=e.request) ||
        (!batch.empty() && (e.target!=batch.front().target || e.request!=batch.front().request)))
      return false;
    if (e.action==Action::Receipt) {
      const U prior=batch.empty() ? state_.retired_through : batch.back().segment;
      const auto next=state_.routes.upper_bound({prior,UINT64_MAX});
      if (e.route || e.revision!=revision_ || e.predecessor!=prior ||
          next==state_.routes.end() || e.segment!=next->first[0] || e.segment>e.target ||
          (!batch.empty() && batch.front().sequence!=e.sequence) || batch.size()>=e.sequence ||
          (batch.size()+1==e.sequence)!=(e.segment==e.target)) return false;
      batch.push_back(e);
    } else {
      if (batch.empty() || batch.front().sequence>batch.size() || e.segment!=state_.segment ||
          e.route!=batch.size()-batch.front().sequence || !e.revision || e.route>=e.sequence ||
          e.ticks<=0 || !e.margin || !e.fee || !e.lots || e.state>36 ||
          (e.route && (e.sequence!=batch.back().sequence || e.published!=batch.back().published)) ||
          (e.route+1==e.sequence)==state_.routes.contains({e.segment,e.route+1})) return false;
      batch.push_back(e);
      if (e.route+1==e.sequence) return replace(e.target,batch.front().sequence) && observe(e);
    }
    state_.view={};
    return true;
  }
  bool observe(const Event& e) {
    const auto& w=state_.accounts.at(e.scope.account_id);
    const auto& c=state_.contracts.at(instrument(e.scope));
    if (w.filled>w.admitted || w.admitted>w.base/w.margin ||
        (w.fee && w.admitted>(w.base-w.admitted*w.margin)/w.fee)) return false;
    const U held=w.admitted-w.filled;
    const U net=c.buys>=c.sells ? c.buys-c.sells : c.sells-c.buys;
    if (net>INT64_MAX) return false;
    state_.view={held,w.filled,w.filled*w.fee,w.filled*w.margin,held*w.margin,held*w.fee,
        w.base-w.admitted*w.margin-w.admitted*w.fee,c.buys>=c.sells ? Amount(net) : -Amount(net),
        c.longs,c.shorts};
    return true;
  }

public:
  CounterReplayV1(runtime::ReplayManifestV1 m,State initial)
      :state_(std::move(initial)),revision_(m.scope.revision) {}
  const State& state() const { return state_; }

  bool apply(runtime::EventEnvelopeV1 envelope,const Event& e,runtime::BusinessClockV1) {
    if (e.scope.tenant_id!=envelope.tenant_id || !e.segment ||
        e.origin<Origin::Owner || e.origin>Origin::Query) return false;
    if (e.segment<=state_.retired_through) return false;
    if (e.action==Action::Receipt || e.action==Action::Retire) return checkpoint(e);
    if (!state_.pending.empty()) return false;
    if (e.action==Action::Bind) return bind(e) && observe(e);
    auto it=state_.routes.find({e.segment,e.route});
    return it!=state_.routes.end() && it->second.scope==e.scope && it->second.vendor==e.vendor &&
        e.day==state_.day && transition(e,it->second) && observe(e);
  }
  // Runtime already proved exact redelivery, including the original input.
  // Select the current observation without repeating a financial effect.
  bool duplicate(runtime::EventEnvelopeV1,const Event& e,runtime::BusinessClockV1) {
    auto it=state_.routes.find({e.segment,e.route});
    return it!=state_.routes.end() && it->second.scope==e.scope &&
           it->second.vendor==e.vendor && observe(e);
  }
  Text compare(const CounterViewV1& expected) const {
    const auto& v=state_.view;
    if (v.held!=expected.held) return "held";
    if (v.filled!=expected.filled) return "filled";
    if (v.commission!=expected.commission) return "commission";
    if (v.used_margin!=expected.used_margin) return "used_margin";
    if (v.frozen_margin!=expected.frozen_margin) return "frozen_margin";
    if (v.frozen_fees!=expected.frozen_fees) return "frozen_fees";
    if (v.available!=expected.available) return "available";
    if (v.position!=expected.position) return "position";
    if (v.longs.today!=expected.longs.today) return "longs.today";
    if (v.longs.yesterday!=expected.longs.yesterday) return "longs.yesterday";
    if (v.longs.frozen_today!=expected.longs.frozen_today) return "longs.frozen_today";
    if (v.longs.frozen_yesterday!=expected.longs.frozen_yesterday) return "longs.frozen_yesterday";
    if (v.longs.pending_open!=expected.longs.pending_open) return "longs.pending_open";
    if (v.shorts.today!=expected.shorts.today) return "shorts.today";
    if (v.shorts.yesterday!=expected.shorts.yesterday) return "shorts.yesterday";
    if (v.shorts.frozen_today!=expected.shorts.frozen_today) return "shorts.frozen_today";
    if (v.shorts.frozen_yesterday!=expected.shorts.frozen_yesterday) return "shorts.frozen_yesterday";
    if (v.shorts.pending_open!=expected.shorts.pending_open) return "shorts.pending_open";
    return {};
  }
};
using CounterReplaySessionV1=runtime::ReplaySnapshotSessionV1<
    CounterEventV1,CounterViewV1,CounterReplayV1>;
}

#pragma once

#include <gtrader/execution_projection/counter_evidence_v1.hpp>
#include <gtrader/runtime/replay_snapshot_v1.hpp>
#include <map>
#include <set>
#include <string>
#include <tuple>

namespace gtrader::execution_projection::counter {

// Cold comparison only. No owner, gateway, permission, ticket issuer or
// callback is retained. The expected view is visible only to compare().
class CounterReplayV1 final {
  using Action=CounterActionV1;
  using Origin=CounterOriginV1;
  using Event=CounterEventV1;
  using Risk=CounterPositionRiskV1;
  using Rule=Risk::CloseRule;
  using Key=std::array<U,2>;
  using Triple=std::array<U,3>;
  struct Wallet {
    U opening{},margin{},fee{},admitted{},filled{};
    bool operator==(const Wallet&) const=default;
  };
  struct Contract {
    Risk::Initial initial{};
    Risk::Buckets longs{},shorts{};
    U buys{},sells{};
    bool operator==(const Contract&) const=default;
  };
  struct Stream {
    Scope scope{};
    Vendor vendor{};
    U producer{},epoch{},reports{},last_event{},changes{},connection{};
    bool disconnected{};
    bool operator==(const Stream&) const=default;
  };
  struct Order {
    U route{},day{},lots{},today{},filled{},protected_end{},notional_ticks{};
    U last_event{},last_sequence{},cancel{};
    Side side{};
    Offset offset{};
    Amount limit{};
    Id reference,system;
    char server{};
    bool prior_first{},rejected{},cancelled{},was_full{};
    Risk::Finality proof{};
    bool operator==(const Order&) const=default;
  };
  struct Fill {
    U order{};
    Id execution;
    U original{},effective{},revision{};
    Amount price{},effective_price{};
    bool operator==(const Fill&) const=default;
  };

public:
  // All keys are logical identities. In particular, the same external
  // reference in a different session cannot consume a prior reservation.
  struct State {
    U day{},segment{};
    CounterViewV1 view{};
    std::map<U,Wallet> accounts;
    std::map<Triple,Contract> contracts;
    std::map<Key,Stream> routes;
    std::map<Key,Order> orders;
    std::map<Triple,Fill> fills;
    std::set<Key> commands,events;
    std::set<Triple> corrections,change_events;
    std::set<std::array<U,4>> sources;
    std::set<std::tuple<U,Vendor,U,U,Action,char,std::string>> native;
    bool operator==(const State&) const=default;
  };

private:
  State state_;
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
    if (e.origin!=Origin::Owner || e.segment<state_.segment || e.day<state_.day ||
        (e.segment==state_.segment && e.day!=state_.day) || e.day!=s.trading_day ||
        e.day>99991231 || !contracts::TradingDayV1{1,1,std::uint32_t(e.day)}.valid() ||
        !s.account_id || !s.venue_id || !s.instrument_id || !s.venue_session_id || !s.book_id ||
        !s.producer_id || !s.partition_key || !s.epoch || !s.feed_id || !s.feed_epoch ||
        !s.feed_partition || !e.margin || e.vendor>Vendor::Fix || !e.producer || !e.epoch ||
        !state_.sources.insert({e.segment,s.producer_id,s.partition_key,s.epoch}).second ||
        !state_.sources.insert({e.segment,e.producer,s.partition_key,e.epoch}).second ||
        (n.close_rule!=Rule::Explicit && n.close_rule!=Rule::TodayFirst &&
         n.close_rule!=Rule::YesterdayFirst)) return false;
    if (e.day!=state_.day) {
      for (auto& [key,c]:state_.contracts) {
        rollover(c.longs);
        rollover(c.shorts);
      }
      state_.day=e.day;
    }
    state_.segment=e.segment;
    auto& w=state_.accounts.try_emplace(s.account_id,Wallet{e.opening,e.margin,e.fee}).first->second;
    auto& c=state_.contracts.try_emplace(instrument(s),Contract{
        n,{n.long_today,n.long_yesterday},{n.short_today,n.short_yesterday}}).first->second;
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
  bool update(const Event& e,Order& o,U filled,U end) {
    if (filled>end || end>o.lots) return false;
    auto& c=state_.contracts.at(instrument(e.scope));
    auto& w=state_.accounts.at(e.scope.account_id);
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
    if (!valid(b) || !adjust(w.filled,o.filled,filled) || w.filled>w.admitted ||
        !adjust(o.side==Side::Buy ? c.buys : c.sells,o.filled,filled)) return false;
    o.filled=filled;
    o.protected_end=end;
    o.was_full|=filled==o.lots;
    return true;
  }
  bool reserve(const Event& e) {
    if (e.segment!=state_.segment || e.origin!=Origin::Owner || !e.lots || e.lots>INT32_MAX ||
        (e.side!=Side::Buy && e.side!=Side::Sell) || !capabilities(e.vendor).supports(e.offset))
      return false;
    auto& w=state_.accounts.at(e.scope.account_id);
    if (!adjust(w.admitted,0,e.lots) || w.admitted>w.opening/w.margin ||
        (w.fee && w.admitted>(w.opening-w.admitted*w.margin)/w.fee)) return false;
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
      auto& c=state_.contracts.at(instrument(e.scope));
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
    if (f.effective>o.filled || e.lots>o.lots-(o.filled-f.effective) ||
        (e.lots ? !contracts::within_positive_limit_v1(o.side,o.limit,e.ticks) ||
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
        !state_.corrections.insert({e.segment,e.scope.venue_session_id,e.correction}).second ||
        !state_.change_events.insert({e.segment,e.route,e.event}).second) return false;
    ++stream.changes;
    return stream.producer==e.producer && stream.epoch==e.epoch && trade(e,o,it->second);
  }
  bool report(const Event& e,Order& o,Stream& stream) {
    if (!o.reference || o.reference!=e.reference || !e.event || e.sequence!=stream.reports+2 ||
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
      return true;
    }
    if (e.action!=Action::Fill || e.revision || !claim(e,Action::Fill,e.execution)) return false;
    auto [it,inserted]=state_.fills.emplace(Triple{e.segment,e.route,e.event},
                                          Fill{e.order,e.execution,e.lots,0,0,e.ticks});
    return inserted && trade(e,o,it->second);
  }
  bool transition(const Event& e,Stream& stream) {
    if ((e.action==Action::QueryEvidence)!=(e.origin==Origin::Query)) return false;
    switch (e.action) {
      case Action::QueryEvidence: return true;
      case Action::OrderNotice: case Action::TradeNotice: case Action::Failure:
        return e.origin==Origin::Push;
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
    if ((e.side!=Side{} && e.side!=o.side) || (e.offset!=Offset::Unknown && e.offset!=o.offset))
      return false;
    switch (e.action) {
      case Action::Submit:
        if (e.origin!=Origin::Owner || e.segment!=state_.segment || o.reference ||
            e.lots!=o.lots || e.ticks<=0 || !e.event || !claim(e,Action::Submit,e.reference) ||
            !state_.commands.insert({e.segment,e.event}).second) return false;
        o.reference=e.reference;
        o.limit=e.ticks;
        return true;
      case Action::Cancel:
        if (e.origin!=Origin::Owner || !e.cancel || !o.reference || o.cancel ||
            o.rejected || o.filled==o.lots || !state_.commands.insert({e.segment,e.cancel}).second)
          return false;
        o.cancel=e.cancel;
        return true;
      case Action::Final: {
        const auto& p=e.finality;
        if (e.origin!=Origin::Owner || (!o.rejected && !o.cancelled && !o.was_full) ||
            !p.absent || !p.late_window_closed || p.filled!=o.filled ||
            p.last_event!=o.last_event || p.cut<o.last_sequence) return false;
        if (p==o.proof) return true;
        if (p.cut<=o.proof.cut || !update(e,o,o.filled,o.filled)) return false;
        o.proof=p;
        return true;
      }
      case Action::Correct: return e.origin==Origin::Push && correct(e,o,stream);
      case Action::Accepted: case Action::Rejected: case Action::Cancelled:
      case Action::Fill: return e.origin==Origin::Push && report(e,o,stream);
      default: return false;
    }
  }
  bool observe(const Event& e) {
    const auto& w=state_.accounts.at(e.scope.account_id);
    const auto& c=state_.contracts.at(instrument(e.scope));
    const U held=w.admitted-w.filled;
    const U net=c.buys>=c.sells ? c.buys-c.sells : c.sells-c.buys;
    if (net>INT64_MAX) return false;
    state_.view={held,w.filled,w.filled*w.fee,w.filled*w.margin,held*w.margin,held*w.fee,
        w.opening-w.admitted*w.margin-w.admitted*w.fee,c.buys>=c.sells ? Amount(net) : -Amount(net),
        c.longs,c.shorts};
    return true;
  }

public:
  CounterReplayV1(runtime::ReplayManifestV1,State initial):state_(std::move(initial)) {}
  const State& state() const { return state_; }

  bool apply(runtime::EventEnvelopeV1 envelope,const Event& e,runtime::BusinessClockV1) {
    if (e.scope.tenant_id!=envelope.tenant_id || !e.segment ||
        e.origin<Origin::Owner || e.origin>Origin::Query) return false;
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

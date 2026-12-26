#pragma once
#include <gtrader/execution_projection/counter_journal_v1.hpp>
#include <gtrader/execution_projection/counter_replay_v1.hpp>
#include <gtrader/runtime/replay_source_v1.hpp>
#include <set>

namespace gtrader::execution_projection::counter {

// Cold, read-only comparison of a sealed owner stream against a complete
// independent account enumeration. No result carries a trading permission.
class CounterCutV1 final {
public:
  struct Window {
    runtime::ReplayScopeV1 owner{};
    U segment{},route{},term{},connection{},query_connection{},published{},snapshot{},through{};
    int front{},session{}; // original CTP FrontID and SessionID
    bool operator==(const Window&) const=default;
  };
  // Supplied by the independent controller, never inferred from the answers
  // or by taking the last row of a potentially truncated local archive.
  struct Anchor {
    Binding binding;
    Window window;
    runtime::ReplaySealV1 seal;
    U max_records{};
    std::array<U,4> requests{}; // Order, Trade, Position, Funds
  };
  struct Answer {
    Binding binding;
    Window window;
    Page end;
    U count{};
    bool exhaustive{}; // all pages and deltas at snapshot, beyond Page::last
    std::span<const Row> rows;
  };
  enum class Status { Unknown,Conflict,Matched };
  using Value=std::variant<std::monostate,U,Amount,Id>;
  struct Result {
    Status status{Status::Unknown};
    runtime::ReplayDifferenceV1 first{};
    std::optional<Query> query;
    U request{},row{},order{};
    Value expected,actual;
    U original{},notices{},booked{},query_evidence{},independent_rows{};
    std::optional<Funds> funds;
    std::optional<Row> query_only; // candidate evidence only, no owner ordinal assigned
    Window window{};
    Scope scope{};
  };

private:
  friend class CounterAccountCutV1;
  static constexpr std::array kinds{Query::Order,Query::Trade,Query::Position,Query::Funds};
  using Action=CounterActionV1;
  using Origin=CounterOriginV1;
  struct Parent {
    U ordinal{},cumulative{};
    bool seen{};
  };
  struct Fill {
    const CounterRecordV1* original{};
    U ordinal{},lots{};
    Amount price{};
    U order_lots{};
    Amount order_limit{};
    Id native_system;
    U cumulative{};
    bool seen{};
  };
  struct Ledger {
    std::map<U,Parent> orders;
    std::map<Text,Fill> fills;
    std::vector<Fill*> chronology;
    struct Trace { std::vector<const CounterRecordV1*> rows; bool complete{}; };
    std::array<Trace,4> query_trace{};
    bool disconnected{};
    const CounterRecordV1* bind{};
    const CounterRecordV1* last{};
    const CounterReplayV1::State& state;
    explicit Ledger(const CounterReplayV1::State& current):state(current) {}
    Result result{};

    bool fail(Text field,Status status=Status::Conflict,Value expected={},Value actual={}) {
      result.status=status;
      result.first.field=field;
      result.expected=expected;
      result.actual=actual;
      return false;
    }

    const auto& parent(U id) const {
      return state.orders.at({bind->input.segment,id});
    }

    // CounterReplayV1 checks each transition and observation. Retain just
    // the native lookup keys and first-difference coordinates for this cut.
    bool index(const CounterRecordV1& r) {
      const auto& e=r.input;
      result.first.ordinal=r.ordinal;
      result.order=e.order;
      if (e.origin==Origin::Query) {
        ++result.query_evidence;
        return true;
      }
      if (disconnected) return fail("session.closed",Status::Unknown);
      ++result.original;
      last=&r;
      switch (e.action) {
        case Action::Bind: bind=&r; return true;
        case Action::Withdraw:
          // A never-transmitted local ticket has no external order to
          // search for. A query returning it will still fail the native ID join.
          return (parent(e.order).withdrawn && orders.erase(e.order)==1) ||
                 fail("order.withdrawal",Status::Unknown);
        case Action::OrderNotice: case Action::TradeNotice:
          if (e.action==Action::OrderNotice &&
              (e.front!=result.window.front || e.session!=result.window.session))
            return fail("notice.session");
          if (state.unresolved_for(e.scope.account_id))
            return fail(e.action==Action::OrderNotice ? "notice.order" : "notice.trade");
          ++result.notices;
          return true;
        case Action::Disconnected:
          disconnected=true;
          return true;
        case Action::Failure: case Action::Isolated:
          return fail("session.unresolved",Status::Unknown);
        case Action::AmendNotice:
          if (e.origin==Origin::Push) ++result.notices;
          break;
        case Action::Fill: {
          // A later amendment changes the order, never the terms in force
          // when an earlier execution was received.
          const auto& o=parent(e.order);
          const Fill fill{&r,r.ordinal,e.lots,e.ticks,o.live_lots,o.live_limit,o.native_system};
          auto [it,fresh]=fills.emplace(e.execution.view(),fill);
          if (state.unresolved_for(e.scope.account_id) || !fresh) return fail("trade.booked");
          chronology.push_back(&it->second);
          ++result.booked;
          break;
        }
        case Action::Correct: {
          auto& f=fills.at(e.execution.view());
          f.ordinal=r.ordinal;
          f.lots=e.lots;
          f.price=e.ticks;
          break;
        }
        case Action::Accepted: case Action::Rejected: case Action::Cancelled: {
          ++result.booked;
          break;
        }
        default: break;
      }
      orders[e.order].ordinal=r.ordinal;
      return true;
    }

    bool native(Text field,const Id& version,const auto& q) {
      const auto& actual=q.native_system ? q.native_system : q.system;
      const auto& expected=version ? version : q.system;
      return expected==actual || fail(field,Status::Conflict,expected,actual);
    }

    bool check_order(const Order& q) {
      const auto& m=bind->input;
      auto key=state.references.find({m.segment,m.route,std::string(q.reference.view())});
      if (key==state.references.end()) {
        result.query_only=q;
        result.first.ordinal=0;
        return fail("order.reference",Status::Unknown,{},q.reference);
      }
      result.order=key->second;
      auto& p=orders.at(result.order);
      result.first.ordinal=p.ordinal;
      if (std::exchange(p.seen,true)) return fail("order.duplicate");
      const auto& o=parent(result.order);
      if (o.pending_amend) return fail("order.amend_pending",Status::Unknown);
      if (o.live_reference!=q.reference)
        return fail("order.reference",Status::Conflict,o.live_reference,q.reference);
      if (!o.system && !o.rejected) return fail("order.unacknowledged",Status::Unknown);
      if (o.system!=q.system) return fail("order.system",Status::Conflict,o.system,q.system);
      if (!native("order.native_system",o.native_system,q)) return false;
      if (o.server!=q.server || o.side!=q.side || o.offset!=q.offset) return fail("order.terms");
      if (q.front!=result.window.front || q.session!=result.window.session)
        return fail("order.session");
      if (o.live_limit!=q.limit_ticks) return fail("order.price",Status::Conflict,o.live_limit,q.limit_ticks);
      if (o.live_lots!=q.lots) return fail("order.lots",Status::Conflict,o.live_lots,q.lots);
      if (o.filled!=q.filled) return fail("order.filled",Status::Conflict,o.filled,q.filled);
      if (q.cancel_id && o.cancel!=q.cancel_id) return fail("order.cancel_id");
      if (o.cancel && !o.cancelled && o.filled<o.live_lots)
        return fail("order.cancel_pending",Status::Unknown);
      const auto state=o.rejected ? State::Rejected : o.filled==o.live_lots ? State::Filled :
          o.cancelled ? State::Cancelled : o.filled ? State::Partial : State::Working;
      return state==q.state || fail("order.state",Status::Conflict,U(state),U(q.state));
    }

    bool check_trade(const Trade& q) {
      auto it=fills.find(q.execution.view());
      if (it==fills.end()) {
        result.query_only=q;
        result.first.ordinal=0;
        return fail("trade.execution",Status::Unknown,{},q.execution);
      }
      auto& f=it->second;
      const auto& e=f.original->input;
      result.order=e.order;
      result.first.ordinal=f.ordinal;
      if (std::exchange(f.seen,true)) return fail("trade.duplicate");
      if ((!q.reference && e.vendor!=Vendor::Tap) || (q.reference && e.reference!=q.reference) ||
          e.system!=q.system || e.server!=q.server || e.side!=q.side || e.offset!=q.offset)
        return fail("trade.order");
      if (!native("trade.native_system",f.native_system,q)) return false;
      if (!f.lots || f.lots!=q.lots) return fail("trade.lots",Status::Conflict,f.lots,q.lots);
      if (q.terms && (q.terms->original!=f.order_lots || q.terms->limit!=f.order_limit ||
          q.terms->cumulative!=f.cumulative))
        return fail("trade.terms");
      return f.price==q.price_ticks || fail("trade.price",Status::Conflict,f.price,q.price_ticks);
    }

    bool collect(const CounterRecordV1& r,const std::array<U,4>& requests) {
      const auto& e=r.input;
      result.first.ordinal=r.ordinal;
      if (e.action==Action::QueryEvidence) {
        const auto it=std::ranges::find(kinds,Query(e.state));
        if (it==kinds.end()) return fail("query.kind",Status::Unknown);
        const auto k=U(it-kinds.begin());
        auto& trace=query_trace[k];
        const auto prior=trace.rows.size();
        if (!requests[k] || trace.complete || e.request!=requests[k] || e.state!=U(kinds[k]) ||
            (e.event!=1 && e.event!=2) ||
            (e.sequence!=prior+1 && !(e.event==2 && e.sequence==prior))) {
          return fail("query.progress",Status::Unknown);
        }
        if (e.sequence>prior) trace.rows.push_back(&r);
        trace.complete=e.event==2;
      }
      return index(r);
    }

    bool page(const Binding& b,const Answer& a,U k,U request,U max_rows) {
      const auto& w=result.window;
      const auto& q=a.end.request;
      result.first.ordinal=last->ordinal;
      result.query=kinds[k];
      result.request=q.id;
      result.row=result.order=0;
      if (w!=a.window || !same(b,a.binding) || q.connection!=w.query_connection ||
          q.kind!=kinds[k] || !q.id || q.id!=request) {
        return fail("query.identity",Status::Unknown);
      }
      const auto& trace=query_trace[k];
      if ((!trace.rows.empty() && !trace.complete) || (trace.complete && trace.rows.size()!=a.count) ||
          !a.exhaustive || !a.end.last || a.end.error || a.count!=a.rows.size() ||
          a.count>max_rows) {
        return fail("query.incomplete",Status::Unknown);
      }
      // Apply corrected quantities in execution order. Query rows may be
      // sorted differently, and a correction has its own (later) ordinal.
      if (q.kind==Query::Trade) for (auto* fill:chronology) {
        auto& running=orders.at(fill->original->input.order).cumulative;
        if (fill->lots>UINT64_MAX-running) return fail("trade.overflow");
        running+=fill->lots;
        fill->cumulative=running;
      }
      result.independent_rows+=a.rows.size();
      for (const auto& item:a.rows) {
        ++result.row;
        if (item.index()!=U(q.kind)) return fail("query.type");
        if (trace.complete && !observed(trace.rows[result.row-1]->input,item)) {
          result.first.ordinal=trace.rows[result.row-1]->ordinal;
          return fail("query.observation");
        }
        if (q.kind==Query::Order && !check_order(std::get<Order>(item))) return false;
        if (q.kind==Query::Trade && !check_trade(std::get<Trade>(item))) return false;
      }
      if (q.kind==Query::Order) {
        for (const auto& [id,p]:orders) if (!p.seen) {
          result.order=id;
          result.first.ordinal=p.ordinal;
          return fail("order.absent",Status::Unknown);
        }
      } else if (q.kind==Query::Trade) {
        for (const auto& [id,f]:fills) if (f.lots && !f.seen) {
          result.order=f.original->input.order;
          result.first.ordinal=f.ordinal;
          return fail("trade.absent",Status::Unknown);
        }
      }
      return true;
    }

    bool positions(std::span<const Row> rows,const auto& v,bool require_days) {
      if (rows.empty()) return fail("position.absent",Status::Unknown);
      struct Counts { U lots{},today{}; bool dated{},undated{}; };
      std::array<Counts,2> totals{};
      std::set<std::tuple<Direction,char,Text>> details;
      for (const auto& item:rows) {
        ++result.row;
        const auto& p=std::get<Position>(item);
        if (p.direction!=Direction::Long && p.direction!=Direction::Short)
          return fail("position.direction");
        auto& t=totals[U(p.direction)];
        if (!details.emplace(p.direction,p.native_date,p.detail.view()).second)
          return fail("position.duplicate");
        if (p.long_frozen.value_or(0) || p.short_frozen.value_or(0))
          return fail("position.freeze_basis",Status::Unknown);
        if (p.lots>UINT64_MAX-t.lots || p.today.value_or(0)>p.lots) return fail("position.quantity");
        t.lots+=p.lots;
        if (p.today) { t.dated=true; t.today+=*p.today; }
        else t.undated=true;
      }
      for (auto dir:{Direction::Long,Direction::Short}) {
        const auto& t=totals[U(dir)];
        const auto& b=dir==Direction::Long ? v.longs : v.shorts;
        if (require_days && (!t.dated || t.undated))
          return fail("position.basis",Status::Unknown);
        if (b.today>UINT64_MAX-b.yesterday) return fail("position.overflow");
        if (b.today+b.yesterday!=t.lots)
          return fail(dir==Direction::Long ? "position.long" : "position.short",
                      Status::Conflict,b.today+b.yesterday,t.lots);
        if (t.dated && t.undated) return fail("position.basis",Status::Unknown);
        if (t.dated && b.today!=t.today) return fail("position.today",Status::Conflict,b.today,t.today);
      }
      return true;
    }

    bool cash(const Binding& b,const Funds& q,const CounterRecordV1& account) {
      result.funds=q;
      result.first.ordinal=account.ordinal;
      const auto& v=account.expected;
      if (q.currency.view()!=b.reference.currency.code || q.group!=b.currency_group)
        return fail("funds.currency");
      const auto match=[&](Text field,U value,std::optional<Amount> amount) {
        return !amount || (*amount>=0 && U(*amount)==value) || fail(field,Status::Conflict,value,*amount);
      };
      if (v.commission>bind->input.opening) return fail("funds.opening");
      if (!match("funds.balance",bind->input.opening-v.commission,q.balance) ||
          !match("funds.commission",v.commission,q.commission) ||
          !match("funds.margin",v.used_margin,q.margin) ||
          !match("funds.frozen_margin",v.frozen_margin,q.frozen_margin) ||
          !match("funds.frozen_fee",v.frozen_fees,q.frozen_fee)) return false;
      if (q.frozen_cash.value_or(0) || q.frozen_total.value_or(0))
        return fail("funds.freeze_basis",Status::Unknown);
      if (!q.available) return fail("funds.available",Status::Unknown,v.available);
      return match("funds.available",v.available,q.available);
    }
  };

  // Compare only the query columns captured by the journal. The complete
  // independent answer is still required to run the economic comparison.
  static bool observed(const CounterEventV1& e,const Row& item) {
    if (const auto* q=std::get_if<Funds>(&item))
      return e.reference==q->currency && e.target==U(q->available.has_value()) &&
             (!q->available || e.ticks==*q->available);
    if (const auto* p=std::get_if<Position>(&item))
      return e.reference==p->detail && e.target==1+U(p->direction) && e.lots==p->lots &&
             e.revision==U(p->today.has_value()) && (!p->today || e.cumulative==*p->today);
    const auto matches=[&](const auto& r) {
      return e.reference==r.reference && e.system==r.system && e.server==r.server &&
             e.side==r.side && e.offset==r.offset && e.lots==r.lots;
    };
    if (const auto* t=std::get_if<Trade>(&item))
      return matches(*t) && e.execution==t->execution && e.ticks==t->price_ticks;
    if (const auto* o=std::get_if<Order>(&item))
      return matches(*o) && e.target==U(o->state) && e.cumulative==o->filled &&
             e.ticks==o->limit_ticks && e.cancel==o->cancel_id &&
             e.front==o->front && e.session==o->session && e.native_state==o->native_state &&
             e.native_submit==o->native_submit;
    return false;
  }

  static bool same(const Binding& b,const Binding& q) {
    return b.scope==q.scope && b.vendor==q.vendor && b.reference==q.reference &&
           b.broker==q.broker && b.investor==q.investor && b.cash_account==q.cash_account &&
           b.exchange==q.exchange && b.product==q.product && b.contract==q.contract &&
           b.user==q.user && b.currency_group==q.currency_group;
  }

  static bool valid(const Binding& b,const Window& w,const runtime::ReplaySealV1& seal,U max_records) {
    return b.valid() && w.owner.valid() && w.segment && w.term && w.connection &&
        w.query_connection && w.published && w.snapshot && w.owner.tenant==b.scope.tenant_id &&
        (b.vendor==Vendor::Ctp ? w.front && w.session : !w.front && !w.session) &&
        seal.cut.scope==w.owner && seal.manifest.scope==w.owner && !seal.manifest.experiment &&
        seal.cut.attempted && seal.cut.attempted==w.through && seal.cut.attempted<=max_records &&
        !seal.cut.first_loss && seal.manifest.domain==CounterCodecV1::domain &&
        seal.manifest.schema==CounterCodecV1::schema;
  }

  static bool valid(const CounterRecordV1& r,const runtime::ReplayScopeV1& owner) {
    const auto& h=r.event;
    const auto& e=r.input;
    return h.event_id==r.ordinal && h.producer_id==owner.generation &&
        h.producer_sequence==r.ordinal && h.correlation_id==e.order &&
        h.causation_id==U(e.action) && h.schema_version==1;
  }

public:
  [[nodiscard]] static Result compare(const Anchor& pin,const std::filesystem::path& owner_file,
                                      std::span<const Answer> answers) noexcept try {
    Result invalid;
    const auto& w=pin.window;
    const auto& seal=pin.seal;
    const auto& b=pin.binding;
    invalid.window=w;
    invalid.scope=b.scope;
    if (runtime::HotPathIoScopeV1::active() || !valid(b,w,seal,pin.max_records)) {
      invalid.first={seal.cut.first_loss,"anchor"};
      return invalid;
    }
    using Source=runtime::ReplaySourceV1<CounterEventV1,CounterViewV1>;
    auto source=Source::load(owner_file,seal,CounterCodecV1{});
    if (!source) { invalid.first={0,"owner.archive"}; return invalid; }
    if (answers.size()!=kinds.size()) { invalid.first={0,"query.coverage"}; return invalid; }
    runtime::OwnerReplayV1<CounterEventV1,CounterViewV1> replay(seal.manifest,*source);
    CounterReplayV1 domain(seal.manifest,{});
    Ledger ledger(domain.state());
    auto& out=ledger.result;
    out.window=w;
    out.scope=b.scope;
    U published=0;
    for (const auto& r:source->records()) {
      if (!replay.step(domain)) { out.first=replay.difference(); return out; }
      const auto& e=r.input;
      if (!valid(r,w.owner)) {
        out.first={r.ordinal,"owner.envelope"}; return out;
      }
      if (e.segment==w.segment) {
        if (e.published<published || e.published>w.published) {
          out.first={r.ordinal,"owner.published"}; return out;
        }
        published=e.published;
      }
      if (e.route!=w.route || e.segment!=w.segment) {
        if (e.scope.account_id==b.scope.account_id) {
          out.first={r.ordinal,"account.shared"}; return out;
        }
        if (domain.state().unresolved_for(b.scope.account_id)) {
          out.first={r.ordinal,"session.unresolved"}; return out;
        }
        continue;
      }
      if (e.scope!=b.scope || e.vendor!=b.vendor || e.day!=b.scope.trading_day ||
          (e.action==Action::Bind ? e.connection!=0 :
           e.connection!=(e.action==Action::QueryEvidence ? w.query_connection : w.connection))) {
        out.first={r.ordinal,"owner.binding"}; return out;
      }
      if (!ledger.collect(r,pin.requests)) return out;
    }
    if (!replay.complete() || !ledger.bind || !ledger.last || published!=w.published) {
      out.first={seal.cut.attempted,"owner.cut"}; return out;
    }
    if (!domain.state().notices_matched(b.scope.account_id)) {
      out.first={seal.cut.attempted,"notice.pending"}; return out;
    }
    std::set<U> requests;
    for (U k=0;k<answers.size();++k) {
      const auto& a=answers[k];
      if (!ledger.page(b,a,k,pin.requests[k],pin.max_records)) return out;
      if (!requests.insert(a.end.request.id).second) {
        ledger.fail("query.identity",Status::Unknown);
        return out;
      }
      if (kinds[k]==Query::Position) {
        out.row=0;
        if (!ledger.positions(a.rows,ledger.last->expected,false)) return out;
      } else if (kinds[k]==Query::Funds) {
        if (a.rows.size()!=1) { ledger.fail("funds.coverage",Status::Unknown); return out; }
        if (!ledger.cash(b,std::get<Funds>(a.rows.front()),*ledger.last)) return out;
      }
    }
    out.status=Status::Matched;
    out.first={};
    out.order=out.row=out.request=0;
    out.query.reset();
    return out;
  } catch (...) {
    Result unknown;
    unknown.first={0,"evidence.unavailable"};
    return unknown;
  }
};
}

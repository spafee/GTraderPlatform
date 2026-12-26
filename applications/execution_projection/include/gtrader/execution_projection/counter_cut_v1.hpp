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
    U segment{},route{},term{},connection{},query_connection{},published{},snapshot{};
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
    Query query{Query::Instrument};
    U request{},row{},order{};
    Value expected,actual;
    U original{},notices{},booked{},query_evidence{},independent_rows{};
    std::optional<Funds> funds;
    std::optional<Row> query_only; // candidate evidence only, no owner ordinal assigned
    Window window{};
    Scope scope{};
  };

private:
  using Action=CounterActionV1;
  using Origin=CounterOriginV1;
  struct Parent {
    U ordinal{};
    bool seen{};
  };
  struct Fill {
    const CounterRecordV1* original{};
    U ordinal{},lots{};
    Amount price{};
    bool seen{};
  };
  struct Ledger {
    std::map<U,Parent> orders;
    std::map<Text,U> refs;
    std::map<Text,Fill> fills;
    std::map<Text,const CounterEventV1*> raw_trades;
    struct Trace { U count{}; bool complete{}; };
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
        case Action::OrderNotice: case Action::TradeNotice:
          if (e.origin!=Origin::Push) return fail("notice.origin");
          if (e.action==Action::TradeNotice) {
            auto [old,fresh]=raw_trades.emplace(e.execution.view(),&e);
            if (!fresh && *old->second!=e) {
              const auto& t=*old->second;
              if (e.system!=t.system || e.server!=t.server || e.reference!=t.reference ||
                  e.side!=t.side || e.offset!=t.offset || e.lots!=t.lots || e.ticks!=t.ticks)
                return fail("notice.trade");
            }
          } else if (!refs.contains(e.reference.view())) return fail("notice.order",Status::Unknown);
          ++result.notices;
          return true;
        case Action::Disconnected:
          disconnected=true;
          return true;
        case Action::Failure:
          return fail("session.unresolved",Status::Unknown);
        case Action::Submit:
          if (!refs.emplace(e.reference.view(),e.order).second) return fail("order.reference");
          break;
        case Action::Fill: {
          auto it=raw_trades.find(e.execution.view());
          if (it==raw_trades.end()) return fail("trade.notice",Status::Unknown);
          const auto& t=*it->second;
          if (t.system!=e.system || t.server!=e.server || (t.reference && t.reference!=e.reference) ||
              t.side!=e.side || t.offset!=e.offset || t.lots!=e.lots || t.ticks!=e.ticks ||
              !fills.emplace(e.execution.view(),Fill{&r,r.ordinal,e.lots,e.ticks}).second)
            return fail("trade.booked");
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
        case Action::Accepted: case Action::Rejected: case Action::Cancelled:
          ++result.booked;
          break;
        default: break;
      }
      orders[e.order].ordinal=r.ordinal;
      return true;
    }

    const auto& parent(U id) const {
      return state.orders.at({bind->input.segment,id});
    }

    bool check_order(const Order& q) {
      auto key=refs.find(q.reference.view());
      if (key==refs.end()) {
        result.query_only=q;
        result.first.ordinal=0;
        return fail("order.reference",Status::Unknown,{},q.reference);
      }
      result.order=key->second;
      auto& p=orders.at(result.order);
      result.first.ordinal=p.ordinal;
      if (std::exchange(p.seen,true)) return fail("order.duplicate");
      const auto& o=parent(result.order);
      if (!o.system && !o.rejected) return fail("order.unacknowledged",Status::Unknown);
      if (o.system!=q.system) return fail("order.system",Status::Conflict,o.system,q.system);
      if (o.server!=q.server || o.side!=q.side || o.offset!=q.offset) return fail("order.terms");
      if (q.front!=result.window.front || q.session!=result.window.session)
        return fail("order.session");
      if (o.limit!=q.limit_ticks) return fail("order.price",Status::Conflict,o.limit,q.limit_ticks);
      if (o.lots!=q.lots) return fail("order.lots",Status::Conflict,o.lots,q.lots);
      if (o.filled!=q.filled) return fail("order.filled",Status::Conflict,o.filled,q.filled);
      if (q.cancel_id && o.cancel!=q.cancel_id) return fail("order.cancel_id");
      if (o.cancel && !o.cancelled && o.filled<o.lots)
        return fail("order.cancel_pending",Status::Unknown);
      const auto state=o.rejected ? State::Rejected : o.filled==o.lots ? State::Filled :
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
      if (!f.lots || f.lots!=q.lots) return fail("trade.lots",Status::Conflict,f.lots,q.lots);
      if (q.terms && (q.terms->original!=parent(e.order).lots ||
          q.terms->limit!=parent(e.order).limit ||
          q.terms->cumulative<q.lots || q.terms->cumulative>parent(e.order).filled))
        return fail("trade.terms");
      return f.price==q.price_ticks || fail("trade.price",Status::Conflict,f.price,q.price_ticks);
    }

    bool positions(std::span<const Row> rows) {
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
      const auto& v=last->expected;
      for (auto dir:{Direction::Long,Direction::Short}) {
        const auto& t=totals[U(dir)];
        const auto& b=dir==Direction::Long ? v.longs : v.shorts;
        if (b.today>UINT64_MAX-b.yesterday) return fail("position.overflow");
        if (b.today+b.yesterday!=t.lots)
          return fail(dir==Direction::Long ? "position.long" : "position.short",
                      Status::Conflict,b.today+b.yesterday,t.lots);
        if (t.dated && t.undated) return fail("position.basis",Status::Unknown);
        if (t.dated && b.today!=t.today) return fail("position.today",Status::Conflict,b.today,t.today);
      }
      return true;
    }

    bool cash(const Binding& b,const Funds& q) {
      result.funds=q;
      const auto& v=last->expected;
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

  static bool same(const Binding& b,const Binding& q) {
    return b.scope==q.scope && b.vendor==q.vendor && b.reference==q.reference &&
           b.broker==q.broker && b.investor==q.investor && b.cash_account==q.cash_account &&
           b.exchange==q.exchange && b.product==q.product && b.contract==q.contract &&
           b.user==q.user && b.currency_group==q.currency_group;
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
    if (runtime::HotPathIoScopeV1::active() || !b.valid() || !w.owner.valid() ||
        !w.segment || !w.term || !w.connection || !w.query_connection || !w.published ||
        !w.snapshot || w.owner.tenant!=b.scope.tenant_id || seal.cut.scope!=w.owner ||
        (b.vendor==Vendor::Ctp ? !w.front || !w.session : w.front || w.session) ||
        seal.manifest.scope!=w.owner || seal.manifest.experiment || !seal.cut.attempted ||
        seal.cut.attempted>pin.max_records ||
        seal.cut.first_loss || seal.manifest.domain!=CounterCodecV1::domain ||
        seal.manifest.schema!=CounterCodecV1::schema) {
      invalid.first={seal.cut.first_loss,"anchor"};
      return invalid;
    }
    using Source=runtime::ReplaySourceV1<CounterEventV1,CounterViewV1>;
    auto source=Source::load(owner_file,seal,CounterCodecV1{});
    if (!source) { invalid.first={0,"owner.archive"}; return invalid; }
    constexpr std::array kinds{Query::Order,Query::Trade,Query::Position,Query::Funds};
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
      const auto& h=r.event;
      if (h.event_id!=r.ordinal || h.producer_id!=w.owner.generation ||
          h.producer_sequence!=r.ordinal || h.correlation_id!=e.order ||
          h.causation_id!=U(e.action) || h.schema_version!=1) {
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
        continue;
      }
      if (e.scope!=b.scope || e.vendor!=b.vendor || e.day!=b.scope.trading_day ||
          (e.action==Action::Bind ? e.connection!=0 :
           e.connection!=(e.action==Action::QueryEvidence ? w.query_connection : w.connection))) {
        out.first={r.ordinal,"owner.binding"}; return out;
      }
      if (e.action==Action::QueryEvidence) {
        const auto it=std::ranges::find(kinds,Query(e.state));
        if (it==kinds.end()) { out.first={r.ordinal,"query.kind"}; return out; }
        const auto k=U(it-kinds.begin());
        auto& trace=ledger.query_trace[k];
        if (trace.complete || e.request!=pin.requests[k] || e.state!=U(kinds[k]) ||
            (e.event!=1 && e.event!=2) ||
            (e.sequence!=trace.count+1 && !(e.event==2 && e.sequence==trace.count))) {
          out.first={r.ordinal,"query.progress"}; return out;
        }
        trace={e.sequence,e.event==2};
      }
      if (!ledger.index(r)) return out;
    }
    if (!replay.complete() || !ledger.bind || !ledger.last || published!=w.published) {
      out.first={seal.cut.attempted,"owner.cut"}; return out;
    }
    if (ledger.raw_trades.size()!=ledger.fills.size()) {
      out.first={seal.cut.attempted,"trade.pending"}; return out;
    }
    std::set<U> requests;
    for (U k=0;k<answers.size();++k) {
      const auto& a=answers[k];
      const auto& q=a.end.request;
      out.first.ordinal=ledger.last->ordinal;
      out.query=kinds[k];
      out.request=q.id;
      out.row=out.order=0;
      if (w!=a.window || !same(b,a.binding) || q.connection!=w.query_connection ||
          q.kind!=kinds[k] || !q.id || q.id!=pin.requests[k] || !requests.insert(q.id).second) {
        ledger.fail("query.identity",Status::Unknown);
        return out;
      }
      const auto trace=ledger.query_trace[k];
      if ((trace.count && !trace.complete) || (trace.complete && trace.count!=a.count) ||
          !a.exhaustive || !a.end.last || a.end.error || a.count!=a.rows.size()) {
        ledger.fail("query.incomplete",Status::Unknown);
        return out;
      }
      out.independent_rows+=a.rows.size();
      for (const auto& item:a.rows) {
        ++out.row;
        if (item.index()!=U(q.kind)) { ledger.fail("query.type"); return out; }
        if (q.kind==Query::Order && !ledger.check_order(std::get<Order>(item))) return out;
        if (q.kind==Query::Trade && !ledger.check_trade(std::get<Trade>(item))) return out;
      }
      if (q.kind==Query::Order) {
        for (const auto& [id,p]:ledger.orders) if (!p.seen) {
          out.order=id;
          out.first.ordinal=p.ordinal;
          ledger.fail("order.absent",Status::Unknown);
          return out;
        }
      } else if (q.kind==Query::Trade) {
        for (const auto& [id,f]:ledger.fills) if (f.lots && !f.seen) {
          out.order=f.original->input.order;
          out.first.ordinal=f.ordinal;
          ledger.fail("trade.absent",Status::Unknown);
          return out;
        }
      } else if (q.kind==Query::Position) {
        out.row=0;
        if (!ledger.positions(a.rows)) return out;
      } else {
        if (a.rows.size()!=1) { ledger.fail("funds.coverage",Status::Unknown); return out; }
        if (!ledger.cash(b,std::get<Funds>(a.rows.front()))) return out;
      }
    }
    out.status=Status::Matched;
    out.first={};
    out.order=out.row=out.request=0;
    return out;
  } catch (...) {
    Result unknown;
    unknown.first={0,"evidence.unavailable"};
    return unknown;
  }
};
}

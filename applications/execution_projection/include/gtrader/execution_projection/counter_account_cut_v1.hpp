#pragma once
#include <gtrader/execution_projection/counter_cut_v1.hpp>

namespace gtrader::execution_projection::counter {

// One sealed stream, one wallet. Member identities, request IDs, completeness
// and the common cutoff come from the independent controller.
class CounterAccountCutV1 final {
  using Cut=CounterCutV1;
  using Action=CounterActionV1;
  using Key=std::array<U,2>;
public:
  using Status=Cut::Status;
  struct Inventory {
    U venue{},instrument{};
    CounterPositionRiskV1::Buckets longs{},shorts{};
  };
  struct Result:Cut::Result {
    U bindings{},orders{},effective_trades{};
    std::vector<Inventory> inventory{};
  };
  using Window=Cut::Window;
  struct Member {
    Binding binding;
    Window window;
    // Orders and trades for every member, positions once per market/instrument,
    // cash once per account. Zero means this member does not own the query.
    std::array<U,4> requests{};
  };
  struct Anchor {
    runtime::ReplaySealV1 seal;
    U max_records{},day{};
    std::span<const Member> members;
  };
  // Direction of the held position, not the side of the closing order.
  struct Held { U frozen_today{},frozen_yesterday{},pending_open{}; };
  struct Holds { Held longs,shorts; };
  struct Answer {
    Cut::Answer page;
    std::optional<Holds> holds{}; // Mandatory only for position replies.
  };

private:
  struct Lane:Cut::Ledger {
    const Member& member;
    std::array<const Answer*,4> replies{};
    Lane(const Member& m,const CounterReplayV1::State& current):Ledger(current),member(m) {
      result.scope=m.binding.scope;
      result.window=m.window;
    }

    Result difference() const {
      // Preserve only diagnostics. Cash may have passed before a later
      // instrument failed, or an unverified cash row may be the mismatch.
      Result out{result};
      out.funds.reset();
      return out;
    }

    bool check_positions(const Answer& answer,U ordinal) {
      result.first.ordinal=ordinal;
      result.row=0;
      if (!answer.holds) return fail("position.holds",Status::Unknown);
      const auto& s=result.scope;
      const auto& c=state.contracts.at({s.account_id,s.venue_id,s.instrument_id});
      if (!positions(answer.page.rows,c,true)) return false;
      result.row=0;
      const auto match=[&](const auto& b,const Held& h,Text today,Text yesterday,Text pending) {
        if (b.frozen_today!=h.frozen_today)
          return fail(today,Status::Conflict,b.frozen_today,h.frozen_today);
        if (b.frozen_yesterday!=h.frozen_yesterday)
          return fail(yesterday,Status::Conflict,b.frozen_yesterday,h.frozen_yesterday);
        return b.pending_open==h.pending_open || fail(pending,Status::Conflict,b.pending_open,h.pending_open);
      };
      const auto& h=*answer.holds;
      return match(c.longs,h.longs,"long.frozen_today","long.frozen_yesterday","long.pending_open") &&
             match(c.shorts,h.shorts,"short.frozen_today","short.frozen_yesterday","short.pending_open");
    }

    bool check(U k,const CounterRecordV1& account,U contract_ordinal,U max_rows) {
      const auto& a=*replies[k];
      if (!page(member.binding,a.page,k,member.requests[k],max_rows)) return false;
      if (Cut::kinds[k]==Query::Position) return check_positions(a,contract_ordinal);
      if (a.holds) return fail("query.holds");
      if (Cut::kinds[k]!=Query::Funds) return true;
      if (a.page.rows.size()!=1) return fail("funds.coverage",Status::Unknown);
      const auto& q=std::get<Funds>(a.page.rows.front());
      if (!cash(member.binding,q,account)) return false;
      if (!q.balance || !q.commission || !q.margin || !q.frozen_margin || !q.frozen_fee)
        return fail("funds.incomplete",Status::Unknown);
      return true;
    }
  };
  struct Segment { U term,published,seen{}; };
  struct Contract { const Binding* binding; U ordinal{}; };
  static Key market(const Scope& s) { return {s.venue_id,s.instrument_id}; }

  static bool same_account(const Binding& b,const Binding& a) {
    return b.scope.account_id==a.scope.account_id && b.vendor==a.vendor &&
           b.broker==a.broker && b.investor==a.investor && b.cash_account==a.cash_account &&
           b.reference.currency==a.reference.currency && b.currency_group==a.currency_group;
  }

public:
  [[nodiscard]] static Result compare(const Anchor& pin,const std::filesystem::path& owner_file,
                                      std::span<const Answer> answers) noexcept try {
    Result out;
    const auto unknown=[&](Text field,U ordinal=0) {
      out.first={ordinal,field};
      return out;
    };
    const auto& seal=pin.seal;
    if (runtime::HotPathIoScopeV1::active() || pin.members.empty() || !pin.day ||
        pin.members.size()>seal.cut.attempted || seal.cut.attempted>pin.max_records)
      return unknown("anchor",seal.cut.first_loss);
    const auto& first=pin.members.front();
    CounterReplayV1 domain(seal.manifest,{});
    const auto& state=domain.state();
    std::map<Key,Lane> lanes;
    std::map<U,Segment> segments;
    std::set<Key> requests,positions;
    std::map<Key,Contract> contracts;
    std::set<std::tuple<Text,Text,Text>> symbols;
    const Member* funds=nullptr;
    for (const auto& m:pin.members) {
      const auto& b=m.binding;
      const auto& w=m.window;
      out.window=w;
      out.scope=b.scope;
      if (!Cut::valid(b,w,seal,pin.max_records) || !same_account(b,first.binding) ||
          w.snapshot!=first.window.snapshot || !m.requests[0] || !m.requests[1] ||
          !lanes.try_emplace(Key{w.segment,w.route},m,state).second)
        return unknown("anchor.member",seal.cut.first_loss);
      const auto& s=segments.try_emplace(w.segment,Segment{w.term,w.published}).first->second;
      if (s.term!=w.term || s.published!=w.published) return unknown("anchor.segment");
      for (U id:m.requests)
        if (id && !requests.insert({w.query_connection,id}).second) return unknown("anchor.request");

      const auto contract=market(b.scope);
      auto [it,fresh]=contracts.emplace(contract,Contract{&b});
      const auto& base=*it->second.binding;
      if (b.reference.instrument!=base.reference.instrument || b.exchange!=base.exchange ||
          b.product!=base.product || b.contract!=base.contract ||
          (fresh && !symbols.emplace(b.exchange.view(),b.product.view(),b.contract.view()).second))
        return unknown("anchor.contract");
      if (m.requests[2] && !positions.insert(contract).second) return unknown("anchor.position");
      if (m.requests[3] && std::exchange(funds,&m)) return unknown("anchor.funds");
    }
    if (!funds || contracts.size()!=positions.size() || requests.size()!=answers.size())
      return unknown("query.coverage");
    U term=0;
    for (const auto& entry:segments) {
      if (entry.second.term<=term) return unknown("anchor.term");
      term=entry.second.term;
    }
    const auto latest=segments.rbegin()->first;
    for (const auto& m:pin.members)
      if ((m.requests[2] || m.requests[3]) && (m.window.segment!=latest || m.binding.scope.trading_day!=pin.day))
        return unknown("anchor.summary");

    // Answers may arrive in any order. Route by the pinned member and kind,
    // then validate the complete identity and sequence, even for empty pages.
    for (const auto& a:answers) {
      const auto& w=a.page.window;
      const auto& q=a.page.end.request;
      out.window=w;
      out.scope=a.page.binding.scope;
      out.request=q.id;
      out.query=q.kind;
      auto it=lanes.find({w.segment,w.route});
      const auto kind=std::ranges::find(Cut::kinds,q.kind);
      if (it==lanes.end() || kind==Cut::kinds.end()) return unknown("query.identity");
      auto& lane=it->second;
      const U k=kind-Cut::kinds.begin();
      if (!lane.member.requests[k] || std::exchange(lane.replies[k],&a))
        return unknown("query.coverage");
    }

    out={};
    using Source=runtime::ReplaySourceV1<CounterEventV1,CounterViewV1>;
    auto source=Source::load(owner_file,seal,CounterCodecV1{});
    if (!source) return unknown("owner.archive");
    runtime::OwnerReplayV1<CounterEventV1,CounterViewV1> replay(seal.manifest,*source);
    const CounterRecordV1* account=nullptr;
    for (const auto& r:source->records()) {
      const auto& e=r.input;
      out.scope=e.scope;
      out.window={};
      out.window.segment=e.segment;
      out.window.route=e.route;
      if (!replay.step(domain)) { out.first=replay.difference(); return out; }
      if (!Cut::valid(r,seal.cut.scope)) return unknown("owner.envelope",r.ordinal);
      auto s=segments.find(e.segment);
      if (s!=segments.end()) {
        if (!e.published || e.published<s->second.seen || e.published>s->second.published)
          return unknown("owner.published",r.ordinal);
        s->second.seen=e.published;
      }
      if (e.scope.account_id!=first.binding.scope.account_id) continue;
      auto it=lanes.find({e.segment,e.route});
      if (it==lanes.end()) return unknown("owner.member",r.ordinal);
      auto& lane=it->second;
      const auto& w=lane.member.window;
      out.window=w;
      if (e.scope!=lane.member.binding.scope || e.vendor!=lane.member.binding.vendor ||
          (e.action==Action::Bind ? e.connection!=0 :
           e.connection!=(e.action==Action::QueryEvidence ? w.query_connection : w.connection)))
        return unknown("owner.binding",r.ordinal);
      if (!lane.collect(r,lane.member.requests)) return lane.difference();
      // This is the last *account* observation, even if a prior day's late
      // fill came after the designated funds route's last observation.
      account=&r;
      contracts.at(market(e.scope)).ordinal=r.ordinal;
    }
    if (!replay.complete() || !account || state.day!=pin.day || state.segment!=latest)
      return unknown("owner.cut",seal.cut.attempted);
    const auto id=first.binding.scope.account_id;
    out.scope=funds->binding.scope;
    out.window=funds->window;
    if (!state.notices_matched(id)) return unknown("notice.pending",seal.cut.attempted);
    out={};
    for (auto& [key,lane]:lanes) {
      const auto& s=segments.at(key[0]);
      if (!lane.bind || !lane.last || s.seen!=s.published) {
        lane.fail("owner.cut",Status::Unknown);
        return lane.difference();
      }
      const auto ordinal=contracts.at(market(lane.result.scope)).ordinal;
      for (U k=0;k<Cut::kinds.size();++k) {
        if (!lane.member.requests[k]) continue;
        if (!lane.replies[k]) {
          lane.fail("query.coverage",Status::Unknown);
          return lane.difference();
        }
        if (!lane.check(k,*account,ordinal,pin.max_records-out.independent_rows)) return lane.difference();
        out.independent_rows+=lane.replies[k]->page.rows.size();
      }
      out.orders+=lane.replies[0]->page.count;
      out.effective_trades+=lane.replies[1]->page.count;
      out.original+=lane.result.original;
      out.notices+=lane.result.notices;
      out.booked+=lane.result.booked;
      out.query_evidence+=lane.result.query_evidence;
      if (lane.result.funds) out.funds=lane.result.funds;
    }
    out.window=funds->window;
    out.scope=funds->binding.scope;
    out.bindings=lanes.size();
    out.inventory.reserve(contracts.size());
    for (const auto& key:positions) {
      const auto& c=state.contracts.at({id,key[0],key[1]});
      out.inventory.push_back({key[0],key[1],c.longs,c.shorts});
    }
    out.status=Status::Matched;
    return out;
  } catch (...) {
    Result unknown;
    unknown.first={0,"evidence.unavailable"};
    return unknown;
  }
};
}

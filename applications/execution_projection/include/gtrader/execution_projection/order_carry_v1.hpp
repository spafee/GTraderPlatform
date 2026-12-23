#pragma once

#include <gtrader/execution/correction_v2.hpp>
#include <gtrader/execution_projection/memory_sidecar_v1.hpp>
#include <gtrader/execution_projection/simulated_counter_v1.hpp>
#include <gtrader/contracts/market_reference_v1.hpp>
#include <algorithm>
#include <set>
#include <optional>
#include <map>
#include <vector>

namespace gtrader::execution_projection {

// Cold, one-order buy-to-open projection. No authorization or cash transfer.
// The caller supplies independently fenced order history and the complete
// correction stream for this order, including the trusted previous cut.
class OrderCarryV1 {
  using Word=std::uint64_t;
  using Fact=MemoryRouteFactV1;
  using Kind=MemoryRouteKindV1;
  using Correction=execution::ExecutionCorrectionV2;
public:
  struct Origin {
    MemoryScopeV1 scope;
    Fact submit;
    Word correction_producer,correction_epoch,margin,fee;
    bool operator==(const Origin&) const=default;
  };
  struct Cut {
    Word through{},revisions{},filled{},remaining_risk{},charge{},notional_ticks{},cancel_id{};
    bool cancelled{},cancel_final{};
    bool operator==(const Cut&) const=default;
  };
  struct Balance {
    Word position{},reserved{},available{};
    bool operator==(const Balance&) const=default;
  };
  struct State {
    Origin origin;
    Cut cut;
    // Aggregate quantities alone cannot identify the executions that
    // future corrections are permitted to replace. Keep this order only.
    std::vector<Fact> history;
    std::vector<Correction> revisions;
  };

private:
  static bool check(const Origin& origin,std::span<const Fact> rows,
                    std::span<const Correction> corrections,const Cut& proof) {
    using Status=execution::CorrectionStatusV2;
    const auto& s=origin.scope;
    const auto& p=origin.submit.plan;
    if (rows.empty() || rows.size()!=proof.through || rows.front()!=origin.submit ||
        origin.submit.kind!=Kind::Submit || p.side!=contracts::Side::Buy ||
        !origin.correction_producer || !origin.correction_epoch ||
        !origin.margin || !origin.fee || origin.margin>UINT64_MAX-origin.fee ||
        !p.lots || p.lots>65536 || rows.size()>p.lots+4) return false;
    SimulatedCounterV1 book(s,p.lots,1,rows.size());
    execution::ExecutionCorrectionLedgerV2 ledger;
    struct Fill { Word lots,price; };
    std::map<Word,Fill> fills;
    Word filled=0,revision=0;
    for (auto f:rows) {
      if (f.delivery_sequence!=book.facts().size()+1) return false;
      f.delivery_sequence=0;
      if (f.kind==Kind::Rejected || !book.record(s,f)) return false;
      if (f.kind!=Kind::Fill) continue;
      const execution::ExecutionTargetKeyV2 target{s.tenant_id,s.venue_id,s.venue_session_id,f.execution_id};
      if (ledger.append_original(target,f.lots,{s.tenant_id,s.producer_id,s.partition_key,
          s.epoch,f.event_id})!=Status::Applied) return false;
      fills.emplace(f.execution_id,Fill{f.lots,Word(f.price_ticks)});
      filled+=f.lots;
    }
    // record() accepts exact retries. A durable sequence must not grow on a retry.
    if (book.facts().size()!=rows.size()) return false;
    const auto& order=book.orders().front();
    if (order.cancel_request_id!=proof.cancel_id || order.cancelled!=proof.cancelled ||
        (proof.cancel_final && !order.cancelled)) return false;
    for (const auto& c:corrections) {
      if (c.producer_id!=origin.correction_producer || c.source_epoch!=origin.correction_epoch ||
          c.source_key.partition_key!=s.partition_key) return false;
      const auto result=ledger.apply(c);
      if (result==Status::Replay) continue;
      if (result!=Status::Applied || c.producer_sequence!=++revision) return false;
      auto it=fills.find(c.target.execution_id);
      if (it==fills.end()) return false;
      auto& effective=it->second;
      filled-=effective.lots;
      if (c.replacement) {
        const auto& r=*c.replacement;
        if (r.account_id!=p.account_id || r.instrument_id!=p.instrument_id ||
            r.order_id!=p.order_id || r.order_revision!=p.order_revision || r.side!=p.side ||
            r.price_ticks>p.limit_price_ticks || r.quantity_lots>p.lots-filled) return false;
        effective={r.quantity_lots,Word(r.price_ticks)};
      } else effective={};
      filled+=effective.lots;
    }
    Word value=0;
    for (const auto& entry:fills) {
      auto [lots,price]=entry.second;
      if (lots && price>(UINT64_MAX-value)/lots) return false;
      value+=lots*price;
    }
    // A cancellation acknowledgement does not exclude a later execution.
    const Word hold=proof.cancel_final ? 0 : p.lots-filled;
    const Word per_lot=origin.margin+origin.fee;
    return revision==proof.revisions && filled==proof.filled && value==proof.notional_ticks &&
           hold==proof.remaining_risk && filled+hold<=UINT64_MAX/per_lot &&
           (filled+hold)*per_lot==proof.charge;
  }
  static std::optional<State> extend(const Origin& origin,std::span<const Fact> venue,
      std::span<const Correction> corrections,const Cut& proof,const State* prior) {
    if (proof.revisions>corrections.size()) return {};
    std::vector<Correction> unique;
    for (const auto& c:corrections) {
      if (c.producer_sequence==unique.size()+1) unique.push_back(c);
      else if (!c.producer_sequence || c.producer_sequence>unique.size() ||
               c.tie()!=unique[c.producer_sequence-1].tie()) return {};
    }
    if (prior) {
      const auto& old=prior->cut;
      if (prior->origin!=origin || old.through>venue.size() || old.revisions>proof.revisions ||
          (old.cancel_final && (!proof.cancel_final || old.through!=venue.size()))) return {};
      if (prior->history.size()!=old.through || prior->revisions.size()!=old.revisions ||
          !std::ranges::equal(prior->history,venue.first(old.through)) ||
          unique.size()<old.revisions ||
          !std::equal(prior->revisions.begin(),prior->revisions.end(),unique.begin(),
             [](const auto& a,const auto& b){return a.tie()==b.tie();}) ||
          !check(origin,prior->history,prior->revisions,old)) return {};
    }
    if (!check(origin,venue,corrections,proof)) return {};
    return State{origin,proof,{venue.begin(),venue.end()},std::move(unique)};
  }

  static bool balanced(const State& prior,Balance before,Balance after,const Cut& proof) {
    const auto& old=prior.cut;
    if (before.position<old.filled || before.reserved<old.remaining_risk ||
        after.position<proof.filled || after.reserved<proof.remaining_risk ||
        before.position-old.filled!=after.position-proof.filled ||
        before.reserved-old.remaining_risk!=after.reserved-proof.remaining_risk ||
        before.available>UINT64_MAX-old.charge || after.available>UINT64_MAX-proof.charge ||
        before.available+old.charge!=after.available+proof.charge) return false;
    return true;
  }
public:
  // Trusted coordinator supplies the complete ordered manifest and two
  // isolated account cuts. Preserve the original day and event identities.
  // This projection never changes the issuer, cash ledger or send permits.
  struct DayBook {
    contracts::TradingDayV1 day;
    Balance balance;
    std::vector<State> orders;
  };

  // Each candidate comes from an independently verified single-order stream.
  // Reject the whole transition before publishing any result. A later
  // correction may still target a final cancellation, so retain its history.
  [[nodiscard]] static std::optional<DayBook> overnight(
      const DayBook& prior,contracts::TradingDayV1 next,Balance after,
      std::span<const State> candidates) {
    if (next.yyyymmdd<=prior.day.yyyymmdd) return {};
    return transition(prior,next,after,candidates);
  }

  // Later fenced evidence for the SAME carry book, without mixing in
  // today's new orders or changing the calendar day.
  [[nodiscard]] static std::optional<DayBook> revise(
      const DayBook& prior,const DayBook& observed) {
    if (prior.day!=observed.day) return {};
    return transition(prior,observed.day,observed.balance,observed.orders);
  }
private:
  static std::optional<DayBook> transition(
      const DayBook& prior,contracts::TradingDayV1 next,Balance after,
      std::span<const State> candidates) {
    if (!prior.day.valid() || !next.valid() || next.calendar_id!=prior.day.calendar_id ||
        next.calendar_revision!=prior.day.calendar_revision ||
        prior.orders.empty() || candidates.size()!=prior.orders.size()) return {};
    const auto& account=prior.orders.front().origin.scope;
    std::set<std::pair<Word,Word>> orders,executions;
    const auto subtract=[](Balance& balance,const Cut& c) {
      if (balance.position<c.filled || balance.reserved<c.remaining_risk ||
          balance.available>UINT64_MAX-c.charge) return false;
      balance.position-=c.filled;
      balance.reserved-=c.remaining_risk;
      balance.available+=c.charge;
      return true;
    };
    auto before=prior.balance;
    DayBook result{next,after,{}};
    result.orders.reserve(candidates.size());
    for (std::size_t i=0;i<candidates.size();++i) {
      const auto& old=prior.orders[i];
      const auto& state=candidates[i];
      const auto& scope=old.origin.scope;
      const auto& plan=old.origin.submit.plan;
      if (scope.tenant_id!=account.tenant_id || scope.account_id!=account.account_id ||
          scope.venue_id!=account.venue_id || scope.instrument_id!=account.instrument_id ||
          scope.book_id!=account.book_id || scope.trading_day>prior.day.yyyymmdd ||
          !contracts::TradingDayV1{prior.day.calendar_id,prior.day.calendar_revision,
              static_cast<std::uint32_t>(scope.trading_day)}.valid() ||
          !orders.emplace(scope.venue_session_id,plan.order_id).second ||
          !subtract(before,old.cut) || !subtract(after,state.cut)) return {};
      auto verified=extend(state.origin,state.history,state.revisions,state.cut,&old);
      if (!verified || verified->revisions.size()!=state.revisions.size()) return {};
      for (const auto& fact:verified->history)
        if (fact.kind==Kind::Fill &&
            !executions.emplace(scope.venue_session_id,fact.execution_id).second) return {};
      result.orders.push_back(std::move(*verified));
    }
    if (before!=after) return {};
    return result;
  }

public:
  [[nodiscard]] static std::optional<State> project(const Origin& origin,
      const std::filesystem::path& path,std::span<const Fact> venue,
      std::span<const Correction> corrections,const Cut& proof,
      const State* prior=nullptr) {
    MemorySidecarV1 archive(path,origin.scope,MemorySidecarOpenModeV1::RecoverExisting);
    if (!std::ranges::equal(archive.facts(),venue) || !archive.healthy()) return {};
    return extend(origin,venue,corrections,proof,prior);
  }

  // One order changed between two fenced account observations. Replace
  // its old contribution instead of adding the whole recovered position.
  // Concurrent unrelated movements require a separate reconciliation.
  [[nodiscard]] static std::optional<State> carry(const State& prior, Balance before,
      Balance after,const std::filesystem::path& path,std::span<const Fact> venue,
      std::span<const Correction> corrections,const Cut& proof) {
    if (!balanced(prior,before,after,proof)) return {};
    return project(prior.origin,path,venue,corrections,proof,&prior);
  }
  // Alternative cold evidence for the same isolated order. The independent
  // correction stream and finality proof remain mandatory. Never grant funds.
  [[nodiscard]] static std::optional<State> carry_fenced(const State& prior,Balance before,
      Balance after,SimulatedCounterV1& venue,std::span<const Correction> corrections,
      const Cut& proof) {
    if (!balanced(prior,before,after,proof) || venue.scope()!=prior.origin.scope ||
        !venue.fenced() || venue.orders().size()!=1 || venue.facts().size()!=proof.through ||
        proof.through>65540) return {};
    std::vector<Fact> rows(venue.facts().begin(),venue.facts().end());
    for (std::size_t i=0;i<rows.size();++i) rows[i].delivery_sequence=i+1;
    auto next=extend(prior.origin,rows,corrections,proof,&prior);
    if (!next || !venue.claim_recovery()) return {};
    return next;
  }
};
} // namespace gtrader::execution_projection

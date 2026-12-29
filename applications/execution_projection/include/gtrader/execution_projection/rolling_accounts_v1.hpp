#pragma once
#include <array>
#include <functional>
#include <set>

#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <algorithm>
#include <deque>
#include <map>
#include <tuple>
#include <stdexcept>

namespace gtrader::execution_projection {

// Cold, single-owner FIFO netting simulation. The controller supplies verified,
// disjoint Replay::project outputs in economic order, and independent marks in
// the same pinned reference. A group generation identifies one complete batch.
// Never append cumulative snapshots. Interleaved batches require apply_ordered.
class RollingAccountsV1 final {
  using Replay=MemoryBusinessGroupV1::Replay;
  using U=std::uint64_t;
  using I=std::int64_t;
  using Side=contracts::Side;
public:
  struct Mark { contracts::InstrumentV1 instrument; I price_ticks; };
  using Key=std::tuple<U,U,U>; // account, venue, instrument
  // Mark prices are common to all accounts at this venue for the same contract.
  // All currency values here are integer minor units. Missing close rates
  // forbid those actions. Zero, in contrast, is a valid approved fee.
  struct Tariff {
    U version{},account{},day{},fill_ticks{},risk_margin{},open_fee{};
    std::optional<U> close_today{},close_yesterday{};
    // Legacy unqualified terms require a single unambiguous position.
    U venue{},instrument{};
    [[nodiscard]] Key key() const noexcept { return {account,venue,instrument}; }
    [[nodiscard]] U reserve_fee() const noexcept {
      return std::max({open_fee,close_today.value_or(0),close_yesterday.value_or(0)});
    }
    [[nodiscard]] bool valid() const noexcept {
      return bool(venue)==bool(instrument) && version && account && day && fill_ticks>1 && fill_ticks<INT64_MAX && risk_margin &&
          risk_margin<=INT64_MAX && reserve_fee()<=INT64_MAX-risk_margin;
    }
    bool operator==(const Tariff&) const=default;
  };
  enum class Rounding { HalfUp,HalfEven,Truncate };
  struct DayEnd {
    Tariff tariff;
    U numerator{},denominator{}; // Exact per-lot settlement margin in minor units.
    Rounding rounding{};
    // Optional exact schedule in projection order. Last rate is the
    // closing tariff. Live reservations keep their original segment rate.
    std::vector<Tariff> schedule{};
    const Tariff& at(U segment) const { return schedule.empty()?tariff:schedule.at(segment); }
    bool operator==(const DayEnd&) const=default;
    [[nodiscard]] std::optional<I> margin(U lots) const noexcept {
      if (!numerator || !denominator || (rounding!=Rounding::HalfUp &&
          rounding!=Rounding::HalfEven && rounding!=Rounding::Truncate)) return {};
      const auto product=__uint128_t(numerator)*lots;
      auto amount=product/denominator;
      const auto twice=2*(product%denominator);
      if (rounding!=Rounding::Truncate &&
          (twice>denominator || (twice==denominator &&
          (rounding==Rounding::HalfUp || (amount&1))))) ++amount;
      if (amount>INT64_MAX) return {};
      return I(amount);
    }
  };
  struct Statement {
    U day{},version{},opened{},close_today{},close_yesterday{};
    I opening{},prior_lots{},prior_ticks{},position{},mark_ticks{},closed_pnl{},mtm_pnl{},
        commission{},used_margin{},balance{},available{},adjustment{};
    bool operator==(const Statement&) const=default;
  };
  // Keep only the immutable replay inputs for a bounded correction window.
  // Keep the actual fill PnL and revalue just the changed carry and marks.
  // No execution rows, active account references or writer pins are retained.
  static constexpr std::size_t revision_limit=512;
  static constexpr std::size_t maximum_history=2048;
  static constexpr I position_limit=1'000'000'000;
  struct Close {
    U first{},through{},segments{};
    DayEnd terms;
    Statement row;
    // Immutable FIFO evidence. Net position alone loses an intraday
    // reversal that returned to the same side before the settlement cut.
    bool opened_buy{},opened_sell{};
    Side carry_side{};
    // A corrected history must reproduce the original venue-day boundary.
    U first_venue_day{};
    bool operator==(const Close&) const=default;
  };
  struct RevisionDay {
    U through{},previous_version{};
    DayEnd terms;
    I mark_ticks{};
    I adjustment{}; // signed change to this day's closing inventory, at the mark
  };
  // Singular accessors intentionally yield no arbitrary first position.
  [[nodiscard]] std::span<const Close> closings() const noexcept {
    if (ledgers_.size()!=1) return {};
    return ledgers_.begin()->second.history;
  }
  [[nodiscard]] std::span<const Close> closings(const Key& key) const noexcept {
    const auto it=ledgers_.find(key);
    if (it==ledgers_.end()) return {};
    return it->second.history;
  }
  [[nodiscard]] std::size_t daily_size() const noexcept { return ledgers_.size(); }
  [[nodiscard]] std::optional<Statement> statement(const Key& key) const noexcept {
    const auto rows=closings(key);
    if (rows.empty()) return {};
    return rows.back().row;
  }
  [[nodiscard]] U revision() const noexcept { return revision_; }
  [[nodiscard]] const std::optional<Statement>& statement() const noexcept { return statement_; }
  struct Account {
    I opening_balance{},realized{},unrealized{},commission{},used_margin{},
        frozen_margin{},frozen_commission{},balance{},equity{},available{};
    U opened_lots{},closed_lots{};
    bool operator==(const Account&) const=default;
  };

  [[nodiscard]] const std::map<U,Account>& accounts() const noexcept { return cash_; }
  [[nodiscard]] U open_layers() const noexcept { return layers_; }
  // A complete cut is required. An absent position for a known account is flat.
  [[nodiscard]] std::optional<I> position(U account,U venue,U instrument) const {
    if (!cash_.contains(account) || !venue || !instrument) return {};
    const auto found=positions_.find({account,venue,instrument});
    if (found==positions_.end()) return 0;
    I lots=0;
    for (const auto& layer:found->second.fifo)
      if (layer.lots>U(INT64_MAX) || !add(lots,I(layer.lots))) return {};
    return found->second.side==Side::Buy ? lots : -lots;
  }
  explicit RollingAccountsV1(U max_open_layers=UINT64_MAX,U history=revision_limit)
      :limit_(max_open_layers),history_limit_(history) {
    if (!history || history>maximum_history) throw std::invalid_argument("daily history capacity");
  }

  // Call only after explicit finality, including closure of corrections.
  // Rebuild from a preceding checkpoint for any restatement.
  [[nodiscard]] bool apply(const Replay::Projection& p,std::span<const Mark> marks) {
    return ledgers_.empty() && !provisional_ && append(p,marks,false);
  }
  // Caller proves the cross-batch ordering. Index pairs are zero-based and
  // include reversed lines. Check coverage and per-source ordering in O(cuts)
  // cursor space, without duplicating the execution histories.
  [[nodiscard]] bool apply_ordered(std::span<const Replay::Projection* const> cuts,
      std::span<const Mark> marks,std::span<const std::pair<U,U>> line_order) {
    return ledgers_.empty() && !provisional_ && append_many(cuts,marks,false,line_order);
  }
  // A daily cut is distinct from an arbitrary intermediate projection. The
  // owner supplies every segment since the last approved cutoff in order,
  // including any post-cutoff tail still carrying the previous venue date.
  [[nodiscard]] bool settle_day(std::span<const Replay::Projection* const> cuts,
      std::span<const Mark> marks,std::span<const std::pair<U,U>> line_order,
      const DayEnd& end,U protected_today=0) {
    return settle_day(cuts,marks,line_order,{&end,1},{&protected_today,1});
  }
  [[nodiscard]] bool settle_day(std::span<const Replay::Projection* const> cuts,
      std::span<const Mark> marks,std::span<const std::pair<U,U>> line_order,
      std::span<const DayEnd> ends,std::span<const U> protected_today={}) {
    return settle_cut(cuts,marks,line_order,ends,protected_today,false);
  }
  // Each changed key must provide its entire chronological suffix. Reprice
  // account totals once across all contracts, then publish the whole batch.
  [[nodiscard]] std::shared_ptr<const RollingAccountsV1> revised(
      U expected,std::span<const RevisionDay> changes) const try {
    if (runtime::HotPathIoScopeV1::active() || provisional_ || ledgers_.empty() ||
        expected!=revision_ || revision_==UINT64_MAX || changes.empty()) return {};
    auto next=std::make_shared<RollingAccountsV1>(*this);
    std::map<Key,std::vector<RevisionDay>> batches;
    for (const auto& c:changes) {
      const auto& t=c.terms.tariff;
      const auto key=!t.venue && ledgers_.size()==1 ? ledgers_.begin()->first : t.key();
      const auto it=ledgers_.find(key);
      if (it==ledgers_.end() || batches[key].size()>=it->second.history.size()) return {};
      batches[key].push_back(c);
    }
    U depth=0;
    for (const auto& [key,days]:batches) {
      if (!next->restate(key,days)) return {};
      depth=std::max<U>(depth,days.size());
    }
    if (next->layers_>limit_ || !next->consolidate(depth)) return {};
    ++next->revision_;
    return next;
  } catch (...) { return {}; }
  // Cold-only complete, externally reconciled history in business order.
  // A replacement is applied to a private economic view. The signed source
  // projections and their original order quantities remain untouched.
  struct HistoryDay {
    std::span<const Replay::Projection* const> cuts;
    std::span<const Mark> marks;
    std::span<const std::pair<U,U>> order;
    std::span<const DayEnd> terms;
    std::span<const U> protected_today{};
  };
  [[nodiscard]] std::shared_ptr<const RollingAccountsV1> corrected_history(
      U expected,std::span<const HistoryDay> days,
      std::span<const execution::ExecutionCorrectionV2> edits,
      std::span<const execution::ExecutionCorrectionV2> prior={}) const try {
    return corrected_stream(expected,days.size(),[days](U n){return &days[n];},edits,prior);
  } catch (...) { return {}; }

  // Load one authenticated day at a time. The provider owns all spans up to
  // the next call. Neither the hot ledger nor its window is enlarged.
  using DayLoader=std::function<const HistoryDay*(U)>;
  [[nodiscard]] std::shared_ptr<const RollingAccountsV1> corrected_stream(
      U expected,U count,const DayLoader& load,
      std::span<const execution::ExecutionCorrectionV2> edits,
      std::span<const execution::ExecutionCorrectionV2> prior={}) const try {
    if (runtime::HotPathIoScopeV1::active() || provisional_ || expected!=revision_ ||
        revision_==UINT64_MAX || !count || !load || edits.empty() || ledgers_.empty()) return {};
    RollingAccountsV1 baseline(limit_,history_limit_);
    auto next=std::make_shared<RollingAccountsV1>(limit_,history_limit_);
    std::map<execution::SourceEventKeyV2,std::vector<const execution::ExecutionCorrectionV2*>> targets;
    std::set<execution::SourceEventKeyV2> events;
    std::set<std::array<U,4>> corrections;
    const auto identity=[](const execution::ExecutionCorrectionV2& e) {
      return std::array<U,4>{e.tenant_id,e.venue_id,e.target.venue_session_id,e.correction_id};
    };
    for (const auto& edit:edits) {
      if (!events.insert(edit.source_key).second ||
          !corrections.insert(identity(edit)).second)
        return {};
      targets[edit.target_source_key].push_back(&edit);
    }
    // A projected line retains only its latest correction. For a longer
    // existing chain, the caller must supply its complete ordered evidence.
    std::map<execution::SourceEventKeyV2,std::vector<const execution::ExecutionCorrectionV2*>> prior_targets;
    std::set<execution::SourceEventKeyV2> prior_events;
    std::set<std::array<U,4>> prior_ids;
    for (const auto& edit:prior) {
      if (events.contains(edit.source_key) || corrections.contains(identity(edit)) ||
          !prior_events.insert(edit.source_key).second || !prior_ids.insert(identity(edit)).second)
        return {};
      prior_targets[edit.target_source_key].push_back(&edit);
    }
    std::set<execution::SourceEventKeyV2> consumed;
    for (U day=0;day<count;++day) {
      const auto* row=load(day);
      if (!row) return {};
      const auto& d=*row;
      if (!baseline.settle_cut(d.cuts,d.marks,d.order,d.terms,d.protected_today,true)) return {};
      std::vector<Replay::Projection> private_cuts(d.cuts.size());
      std::vector<const Replay::Projection*> inputs;
      for (std::size_t i=0;i<d.cuts.size();++i) {
        auto cut=std::make_unique<Replay::JointHandoff>(*d.cuts[i]->cut);
        // Order ids are unique within this projection. Only external fills
        // of an amended order consume its final native quantity.
        struct Quantity { U limit{},filled{}; };
        struct Change { std::size_t index; U order,before; };
        std::map<U,Quantity> amended;
        std::vector<Change> changes;
        for (auto& line:cut->lines) {
          const auto& f=line.original;
          if (line.final_order_lots) {
            auto& q=amended[f.order_id];
            if ((q.limit && q.limit!=line.final_order_lots) ||
                line.effective_lots>line.final_order_lots-q.filled) return {};
            q.limit=line.final_order_lots;
            q.filled+=line.effective_lots;
          }
          const auto& e=f.envelope;
          const execution::SourceEventKeyV2 source{e.tenant_id,e.producer_id,e.partition_key,
                                                  line.source_epoch,e.event_id};
          if (events.contains(source) || prior_events.contains(source) ||
              (line.correction && events.contains(line.correction->source_key)))
            return {};
          const auto evidence=prior_targets.find(source);
          if (line.correction) {
            const auto& latest=*line.correction;
            if (corrections.contains(identity(latest))) return {};
            auto verified=line;
            verified.correction.reset();
            verified.effective_lots=f.quantity_lots;
            verified.effective_price_ticks=f.price_ticks;
            if (evidence==prior_targets.end()) {
              if (latest.revision!=1 || prior_ids.contains(identity(latest)) ||
                  prior_events.contains(latest.source_key) ||
                  !settlement::apply_settlement_correction_v1(verified,latest,true)) return {};
            } else {
              for (const auto* edit:evidence->second)
                if (!settlement::apply_settlement_correction_v1(verified,*edit,true)) return {};
              prior_targets.erase(evidence);
            }
            if (!verified.correction || verified.correction->tie()!=latest.tie() ||
                verified.effective_lots!=line.effective_lots ||
                verified.effective_price_ticks!=line.effective_price_ticks) return {};
          } else if (evidence!=prior_targets.end()) return {};
          const auto target=targets.find(source);
          if (target==targets.end()) continue;
          const U old=line.effective_lots;
          if (!consumed.insert(source).second) return {};
          for (const auto* edit:target->second) {
            if (line.final_order_lots)
              changes.push_back({std::size_t(edit-edits.data()),f.order_id,line.effective_lots});
            if (!settlement::apply_settlement_correction_v1(line,*edit,true)) return {};
          }
          auto a=std::ranges::find_if(cut->accounts,[&](const auto& row){
            return row.terms.account==f.account_id;
          });
          if (a==cut->accounts.end() || a->cash.filled_lots < old ||
              line.effective_lots>UINT64_MAX-(a->cash.filled_lots-old)) return {};
          a->cash.filled_lots=a->cash.filled_lots-old+line.effective_lots;
        }
        // Per-target chains were checked in original fill order above.
        // Check the cumulative quantity in the supplied edit order, so a
        // later reversal cannot retroactively legitimize an overfill.
        std::ranges::sort(changes,{},&Change::index);
        for (const auto& change:changes) {
          auto& q=amended.at(change.order);
          const auto& replacement=edits[change.index].replacement;
          const U after=replacement ? replacement->quantity_lots : 0;
          if (change.before>q.filled || after>q.limit-(q.filled-change.before)) return {};
          q.filled=q.filled-change.before+after;
        }
        private_cuts[i].cut=std::move(cut);
        inputs.push_back(&private_cuts[i]);
      }
      if (!next->settle_cut(inputs,d.marks,d.order,d.terms,d.protected_today,true)) return {};
    }
    if (!prior_targets.empty() || consumed.size()!=targets.size() || baseline.scope_!=scope_ || baseline.day_!=day_ ||
        baseline.cash_!=cash_ || baseline.currencies_!=currencies_ ||
        baseline.ledgers_.size()!=ledgers_.size()) return {};
    for (const auto& [key,ledger]:ledgers_) {
      const auto& other=baseline.ledgers_.at(key);
      if (ledger.instrument!=other.instrument || ledger.history!=other.history) return {};
    }
    next->revision_=revision_+1;
    return next;
  } catch (...) {return {};}
  // Use on a copy. Disjoint provisional batches accumulate reservations.
  // Discard that copy and replay from final state on any update or release.
  [[nodiscard]] bool preview(const Replay::Projection& p,std::span<const Mark> marks) {
    return ledgers_.empty() && append(p,marks,true);
  }

private:
  struct Layer { I price; U lots; U opened_on{}; };
  struct Position {
    contracts::InstrumentV1 instrument;
    Side side{};
    std::deque<Layer> fifo;
  };
  std::map<Key,Position> positions_;
  std::map<U,Account> cash_;
  std::map<U,contracts::CurrencyV1> currencies_;
  runtime::ReplayScopeV1 scope_{};
  U day_{},layers_{},limit_,history_limit_;
  bool provisional_{};
  std::optional<Statement> statement_;
  struct Ledger {
    contracts::InstrumentV1 instrument{};
    std::vector<Close> history;
  };
  std::map<Key,Ledger> ledgers_;
  U revision_{};

  static bool add(I& value,I delta) {
    if ((delta>0 && value>INT64_MAX-delta) || (delta<0 && value<INT64_MIN-delta))
      return false;
    value+=delta;
    return true;
  }
  static bool charge(I& value,U lots,U rate) {
    return (!rate || lots<=U(INT64_MAX)/rate) && add(value,I(lots*rate));
  }
  static bool pnl(I& total,const Position& pos,const contracts::CurrencyV1& currency,
                  I entry,I exit,U lots) {
    const I diff=pos.side==Side::Buy ? exit-entry : entry-exit;
    const U ticks=U(diff<0 ? -diff : diff);
    if (ticks && lots>UINT64_MAX/ticks) return false;
    const auto amount=Replay::turnover(ticks*lots,pos.instrument,currency);
    return amount && *amount<=U(INT64_MAX) &&
        add(total,diff<0 ? -I(*amount) : I(*amount));
  }

  static U magnitude(I value) noexcept {
    return value<0 ? U(0)-U(value) : U(value);
  }
  // Reprice the FIFO suffix without reconstructing fictional fills at a
  // strategy threshold. The opening direction of a newly surviving carry
  // must be compatible with every subsequent open, including round trips.
  bool restate(const Key& key,std::span<const RevisionDay> changes) {
    auto& ledger=ledgers_.at(key);
    auto suffix=std::span(ledger.history).last(changes.size());
    const auto [id,venue,instrument]=key;
    const auto& unit=currencies_.at(id);
    Position side{ledger.instrument,Side::Buy,{}};
    if (position(id,venue,instrument)!=suffix.back().row.position) return false;
    const Statement* previous=nullptr;
    for (std::size_t i=0;i<changes.size();++i) {
      auto& close=suffix[i];
      auto& r=close.row;
      const auto& c=changes[i];
      const auto& t=c.terms.tariff;
      const auto old=r;
      if (!t.valid() || t.venue!=close.terms.tariff.venue ||
          t.instrument!=close.terms.tariff.instrument || t.account!=id || t.day!=r.day ||
          t.fill_ticks!=close.terms.tariff.fill_ticks ||
          close.through!=c.through || c.previous_version!=r.version || c.mark_ticks<=0 ||
          c.terms.rounding!=close.terms.rounding ||
          (i && (c.terms!=close.terms || c.mark_ticks!=r.mark_ticks || c.adjustment)) ||
          (!i && c.terms==close.terms && c.mark_ticks==r.mark_ticks && !c.adjustment) ||
          c.adjustment < -position_limit || c.adjustment>position_limit ||
          r.close_yesterday>magnitude(r.prior_lots) ||
          r.close_today>r.opened || (r.prior_lots && r.prior_ticks<=0)) return false;
      if (previous) {
        r.prior_lots=previous->position;
        r.prior_ticks=previous->mark_ticks;
      }
      // Preserve the original close-yesterday count and the original
      // buy/sell opens. Extra overnight lots cannot survive a reversal
      // without reclassifying one of those opens as a close.
      if (r.close_yesterday>magnitude(r.prior_lots) ||
          (r.close_yesterday && ((old.prior_lots<0)!=(r.prior_lots<0))) ||
          !add(r.adjustment,c.adjustment) || magnitude(r.adjustment)>U(position_limit)) return false;
      const auto carried=magnitude(r.prior_lots)-r.close_yesterday;
      const auto prior_carried=magnitude(old.prior_lots)-r.close_yesterday;
      const auto today=r.opened-r.close_today;
      if (carried && (r.prior_lots<0 ? close.opened_buy : close.opened_sell)) return false;
      if (carried>U(INT64_MAX) || today>U(INT64_MAX)-carried) return false;
      const auto residual=I(carried+today);
      const auto direction=close.carry_side;
      if ((residual || r.adjustment) && direction!=Side::Buy && direction!=Side::Sell) return false;
      if (carried && (r.prior_lots<0)!=(direction==Side::Sell)) return false;
      // An edit is posted at the new mark, after the original fills.
      // It earns no PnL and charges no trading fee on the edited date.
      r.position=direction==Side::Sell ? -residual : residual;
      if (!add(r.position,r.adjustment) ||
          (r.position && (r.position<0)!=(direction==Side::Sell)) ||
          (r.position!=old.position && magnitude(r.position)>U(position_limit))) return false;
      // Repricing a mixed-version day cannot collapse its historical
      // commission to the last version. Fee edits require full line replay.
      if (c.terms.schedule!=close.terms.schedule) return false;
      const auto margin=c.terms.margin(magnitude(r.position));
      if (!margin) return false;
      if (!c.terms.schedule.empty()) {
        if (t!=close.terms.tariff) return false;
      } else {
      r.commission=0;
      if (!charge(r.commission,r.opened,t.open_fee) ||
          (r.close_today && (!t.close_today || !charge(r.commission,r.close_today,*t.close_today))) ||
          (r.close_yesterday && (!t.close_yesterday ||
              !charge(r.commission,r.close_yesterday,*t.close_yesterday)))) return false;
      }
      // Yesterday's offsets use the original overnight direction. Today's
      // surviving opens can be on the other side after crossing through zero.
      side.side=old.prior_lots<0 ? Side::Sell : Side::Buy;
      if (!pnl(r.closed_pnl,side,unit,r.prior_ticks,old.prior_ticks,r.close_yesterday)) return false;
      if (r.prior_ticks!=old.prior_ticks || carried!=prior_carried || old.mark_ticks!=c.mark_ticks) {
        if (!pnl(r.mtm_pnl,side,unit,old.mark_ticks,old.prior_ticks,prior_carried)) return false;
        side.side=r.prior_lots<0 ? Side::Sell : Side::Buy;
        if (!pnl(r.mtm_pnl,side,unit,r.prior_ticks,c.mark_ticks,carried)) return false;
      }
      side.side=direction;
      if (!pnl(r.mtm_pnl,side,unit,old.mark_ticks,c.mark_ticks,today)) return false;
      r.mark_ticks=c.mark_ticks;
      r.version=t.version;
      r.used_margin=*margin;
      close.terms=c.terms;
      previous=&r;
    }
    const auto& last=suffix.back().row;
    if (positions_.erase(key)) --layers_;
    if (last.position) {
      positions_.emplace(key,Position{ledger.instrument,suffix.back().carry_side,
          {{last.mark_ticks,magnitude(last.position),last.day}}});
      ++layers_;
    }
    return true;
  }

  // Position fields are contract-specific. Opening, balance and available
  // describe the single shared account and are never summed across rows.
  bool consolidate(U depth) {
    for (U n=depth;n;--n) {
      std::map<std::pair<U,U>,I> marks;
      std::map<U,I> openings;
      for (auto& [key,ledger]:ledgers_) {
        const auto [id,venue,instrument]=key;
        const auto& rows=ledger.history;
        if (rows.size()<n) return false;
        const auto& row=rows[rows.size()-n].row;
        const auto [mark,fresh]=marks.emplace(std::pair{venue,instrument},row.mark_ticks);
        if (!fresh && mark->second!=row.mark_ticks) return false;
        const auto opening=rows.size()>n ? rows[rows.size()-n-1].row.balance : row.opening;
        const auto [entry,first]=openings.emplace(id,opening);
        auto& x=cash_.at(id);
        if (first) {
          if (x.frozen_margin || x.frozen_commission) return false;
          x.opening_balance=opening;
          x.realized=x.unrealized=x.commission=x.used_margin=0;
        }
        if (entry->second!=opening || !add(x.realized,row.closed_pnl) ||
            !add(x.realized,row.mtm_pnl) || !add(x.commission,row.commission) ||
            !add(x.used_margin,row.used_margin)) return false;
      }
      if (openings.size()!=cash_.size()) return false;
      for (auto& [id,x]:cash_) {
        x.balance=x.opening_balance;
        if (!add(x.balance,x.realized) || !add(x.balance,-x.commission)) return false;
        x.available=x.equity=x.balance;
        if (!add(x.available,-x.used_margin)) return false;
      }
      for (auto& [key,ledger]:ledgers_) {
        auto& row=ledger.history[ledger.history.size()-n].row;
        const auto& x=cash_.at(std::get<0>(key));
        row.opening=x.opening_balance;
        row.balance=x.balance;
        row.available=x.available;
      }
    }
    if (ledgers_.size()==1) statement_=ledgers_.begin()->second.history.back().row;
    return true;
  }

  struct DailyWork {
    Ledger* ledger{};
    U protected_today{},offsets{};
    std::optional<U> prior_limit{};
  };
  bool fill(const Key& key,const Mark& mark,Side side,I price,U lots,DailyWork* daily,U segment) {
    auto* entry=daily ? &daily->ledger->history.back() : nullptr;
    const auto* end=entry ? &entry->terms : nullptr;
    const auto* tariff=end?&end->at(segment):nullptr;
    auto* row=entry ? &entry->row : nullptr;
    const U id=std::get<0>(key);
    auto& account=cash_.at(id);
    const auto& currency=currencies_.at(id);
    if (mark.instrument.quote_currency_id!=currency.id ||
        (side!=Side::Buy && side!=Side::Sell) || price<=0) return false;
    auto& pos=positions_[key];
    if (!pos.fifo.empty() && pos.instrument!=mark.instrument) return false;
    while (lots && !pos.fifo.empty() && pos.side!=side) {
      const auto limit=daily ? daily->prior_limit : std::nullopt;
      auto layer=pos.fifo.begin();
      if (limit && row->close_yesterday==*limit && layer->opened_on!=tariff->day) {
        // A revaluation can leave an overnight layer ahead of today's
        // fills. Skip it without changing FIFO among today's fills.
        ++layer;
        if (layer==pos.fifo.end() || layer->opened_on!=tariff->day) return false;
      }
      auto& first=*layer;
      U n=std::min(lots,first.lots);
      if (limit && first.opened_on!=tariff->day) n=std::min(n,*limit-row->close_yesterday);
      if (!n || !pnl(row ? row->closed_pnl : account.realized,pos,currency,first.price,price,n))
        return false;
      if (end) {
        const bool today=first.opened_on==tariff->day;
        const auto& rate=today?tariff->close_today:tariff->close_yesterday;
        if (!rate || !charge(row->commission,n,*rate)) return false;
        (today?row->close_today:row->close_yesterday)+=n;
      }
      if (n>UINT64_MAX-account.closed_lots) return false;
      account.closed_lots+=n;
      lots-=n;
      first.lots-=n;
      if (!first.lots) {
        pos.fifo.erase(layer);
        --layers_;
      }
    }
    if (lots) {
      if (lots>UINT64_MAX-account.opened_lots) return false;
      if (end) {
        (side==Side::Buy ? entry->opened_buy : entry->opened_sell)=true;
        if (!charge(row->commission,lots,tariff->open_fee)) return false;
        row->opened+=lots;
      }
      account.opened_lots+=lots;
      pos.side=side;
      pos.instrument=mark.instrument;
      const U opened_on=end?tariff->day:0;
      if (!pos.fifo.empty() && pos.fifo.back().price==price &&
          pos.fifo.back().opened_on==opened_on) pos.fifo.back().lots+=lots;
      else {
        if (layers_==limit_) return false;
        pos.fifo.push_back({price,lots,opened_on});
        ++layers_;
      }
    } else if (pos.fifo.empty()) positions_.erase(key);
    return true;
  }

  // Stage all mutations privately. An absent mark, overflow or resource failure
  // cannot partially consume the generation or release a previous reservation.
  bool append(const Replay::Projection& p,std::span<const Mark> marks,bool preview) {
    const Replay::Projection* one=&p;
    return append_many({&one,1},marks,preview,std::nullopt);
  }
  friend class ContinuousTradingV1;
  // Only a verified owner prefix or a complete reconciled history may
  // contain a post-cutoff segment from the last settled venue day. The
  // first segment after the venue roll must keep its exact tariff.
  bool settle_cut(std::span<const Replay::Projection* const> cuts,
      std::span<const Mark> marks,std::span<const std::pair<U,U>> line_order,
      std::span<const DayEnd> ends,std::span<const U> protected_today,bool verified) {
    if (runtime::HotPathIoScopeV1::active() || provisional_ || ends.empty() ||
        cuts.empty() || !cuts.back() || !cuts.back()->cut ||
        (!protected_today.empty() && protected_today.size()!=ends.size())) return false;
    const U closing=cuts.back()->cut->trading_day;
    if (day_ && (ledgers_.empty() || closing<=day_)) return false;
    for (U i=0;i<cuts.size();++i) {
      if (!cuts[i] || !cuts[i]->cut) return false;
      const U venue_day=cuts[i]->cut->trading_day;
      if (venue_day==closing) continue;
      if (!verified || i || !day_ || venue_day!=day_ || cuts.size()<2) return false;
      for (const auto& end:ends)
        if (!end.schedule.empty() && (end.schedule.size()!=cuts.size() ||
            end.schedule[0]!=end.schedule[1])) return false;
    }
    return append_many(cuts,marks,false,line_order,ends,protected_today);
  }
  // Confirmed native finality and an independently confirmed receipt
  // have both covered this exact prefix. Keep the sealed evidence intact.
  [[nodiscard]] bool apply_terminal(std::span<const Replay::Projection* const> cuts,
      std::span<const Mark> marks,std::span<const std::pair<U,U>> line_order) {
    return ledgers_.empty() && !provisional_ && append_many(cuts,marks,false,line_order,{},{},true);
  }
  using Order=std::optional<std::span<const std::pair<U,U>>>;
  bool append_many(std::span<const Replay::Projection* const> cuts,
      std::span<const Mark> marks,bool preview,Order order,std::span<const DayEnd> ends={},
      std::span<const U> protected_today={},bool terminal=false) try {
    if (runtime::HotPathIoScopeV1::active() || cuts.empty()) return false;
    auto next=*this;
    if (!next.calculate(cuts,marks,preview,order,ends,protected_today,terminal)) return false;
    *this=std::move(next);
    return true;
  } catch (const std::exception&) { return false; }

  using Counts=std::map<U,U>;
  using Terms=std::map<U,const Replay::Funding*>;
  bool stage(const Replay::JointHandoff& cut,bool preview,Counts& remaining,Terms& rates,bool daily,bool terminal) {
    const auto group=cut.origin.cut.scope;
    if (!group.valid() || cut.origin.cut.first_loss || !cut.trading_day ||
        cut.trading_day<day_ || group.generation<=scope_.generation ||
        (day_ && (group.tenant!=scope_.tenant || group.partition!=scope_.partition)) ||
        cut.accounts.empty() || cut.projection_version!=2) return false;
    for (const auto& a:cut.accounts) {
      const auto& t=a.terms;
      const auto& c=a.cash;
      const auto working=terminal ? 0 : c.working_lots;
      if (t.group!=group || !t.account || !t.currency.valid() ||
          !remaining.emplace(t.account,c.filled_lots).second ||
          (!preview && working)) return false;
      const auto [rate,inserted]=rates.emplace(t.account,&t);
      const auto& first=*rate->second;
      if (!inserted && (t.opening_balance!=first.opening_balance ||
          (!daily && (t.margin_per_lot!=first.margin_per_lot || t.fee_per_lot!=first.fee_per_lot))))
        return false;
      if (!day_) {
        if (t.opening_balance>U(INT64_MAX)) return false;
        cash_[t.account].opening_balance=I(t.opening_balance);
        currencies_.emplace(t.account,t.currency);
      }
      if (!cash_.contains(t.account) || currencies_.at(t.account)!=t.currency) return false;
      auto& x=cash_.at(t.account);
      x.unrealized=x.used_margin=0;
      if ((!daily && !charge(x.commission,c.filled_lots,t.fee_per_lot)) ||
          !charge(x.frozen_margin,working,t.margin_per_lot) ||
          !charge(x.frozen_commission,working,t.fee_per_lot)) return false;
    }
    if (remaining.size()!=cash_.size()) return false;
    scope_=group;
    day_=cut.trading_day;
    return true;
  }

  bool calculate(std::span<const Replay::Projection* const> cuts,
      std::span<const Mark> marks,bool preview,Order order,std::span<const DayEnd> ends,
      std::span<const U> protected_today,bool terminal) {
    const bool daily=!ends.empty();
    std::map<std::pair<U,U>,const Mark*> prices;
    for (const auto& m:marks) {
      const auto& i=m.instrument;
      if (!i.valid() || m.price_ticks<=0 ||
          !prices.emplace(std::pair{i.venue_id,i.instrument_id},&m).second) return false;
    }
    struct Source { Counts remaining; U cursor{}; };
    std::vector<Source> sources(cuts.size());
    Terms rates;
    for (U i=0;i<cuts.size();++i) {
      if (!cuts[i] || !cuts[i]->cut ||
          cuts[i]->cut->consumer!=cuts.front()->cut->consumer ||
          !stage(*cuts[i]->cut,preview,sources[i].remaining,rates,daily,terminal)) return false;
    }
    std::map<Key,DailyWork> work;
    if (daily) {
      const bool established=!ledgers_.empty();
      std::vector<std::map<U,std::pair<U,U>>> ceilings(cuts.size());
      std::map<std::pair<U,U>,bool> required;
      for (U j=0;j<ends.size();++j) {
        const auto& t=ends[j].tariff;
        if (!t.valid() || t.day!=day_ || !cash_.contains(t.account)) return false;
        Key key=t.key();
        if (!t.venue) {
          if (ends.size()!=1 || marks.size()!=1) return false;
          key={t.account,marks.front().instrument.venue_id,marks.front().instrument.instrument_id};
        }
        const auto [id,venue,instrument]=key;
        const auto& m=*prices.at({venue,instrument});
        required[{venue,instrument}]=true;
        if (m.instrument.quote_currency_id!=currencies_.at(id).id ||
            (established && !ledgers_.contains(key))) return false;
        auto& ledger=ledgers_[key];
        if (!work.emplace(key,DailyWork{&ledger,protected_today.empty()?0:protected_today[j]}).second)
          return false;
        const auto& schedule=ends[j].schedule;
        if (!schedule.empty() && (schedule.size()!=cuts.size() || schedule.back()!=t)) return false;
        for (U part=0;part<cuts.size();++part) {
          const auto& rate=ends[j].at(part);
          if (!rate.valid() || rate.key()!=t.key() || rate.day!=day_ ||
              (part && rate!=ends[j].at(part-1) && rate.version<=ends[j].at(part-1).version))
            return false;
          auto& [margin,fee]=ceilings[part][id];
          margin=std::max(margin,rate.risk_margin);
          fee=std::max(fee,rate.reserve_fee());
        }
        auto& rows=ledger.history;
        Statement row{};
        row.day=day_;
        row.version=t.version;
        row.mark_ticks=m.price_ticks;
        row.opening=cash_.at(id).opening_balance;
        if (!rows.empty()) {
          if (ledger.instrument!=m.instrument) return false;
          row.prior_ticks=rows.back().row.mark_ticks;
          row.prior_lots=rows.back().row.position;
          row.opening=rows.back().row.balance;
        } else ledger.instrument=m.instrument;
        const Side prior_side=rows.empty() ? Side{} : rows.back().carry_side;
        if (rows.size()==history_limit_) rows.erase(rows.begin());
        rows.push_back({cuts.front()->cut->origin.cut.scope.generation,
                        scope_.generation,cuts.size(),ends[j],row,false,false,prior_side,
                        cuts.front()->cut->trading_day});
      }
      if (work.size()!=ledgers_.size() || required.size()!=prices.size() ||
          ceilings.front().size()!=rates.size()) return false;
      // The independent gross-only projection uses the highest per-lot
      // rates of this account. The daily book prices each key separately.
      for (U part=0;part<cuts.size();++part)
        for (const auto& a:cuts[part]->cut->accounts) {
          const auto& t=a.terms;
          if (ceilings[part].at(t.account)!=std::pair{t.margin_per_lot,t.fee_per_lot}) return false;
        }
      if (std::ranges::any_of(protected_today,[](U n){return n!=0;})) {
        for (const auto* p:cuts)
          for (const auto& line:p->cut->lines) {
            const auto& f=line.original;
            if (!line.effective_lots) continue;
            auto& x=work.at({f.account_id,f.venue_id,f.instrument_id});
            if (!x.protected_today || f.side==x.ledger->history.back().carry_side) continue;
            auto& total=x.offsets;
            if (line.effective_lots>UINT64_MAX-total) return false;
            total+=line.effective_lots;
          }
        for (auto& [key,x]:work) if (x.protected_today) {
          const auto& close=x.ledger->history.back();
          if (close.carry_side==Side{} || x.offsets<x.protected_today) return false;
          x.prior_limit=std::min(x.offsets-x.protected_today,magnitude(close.row.prior_lots));
        }
      }
    }
    // Replay already validated correction targets and reconciled each order.
    // A reverse has no price and consumes neither commission nor inventory.
    const auto consume=[&](U i,U j) {
      if (i>=cuts.size() || j!=sources[i].cursor || j>=cuts[i]->cut->lines.size())
        return false;
      auto& remaining=sources[i].remaining;
      const auto& line=cuts[i]->cut->lines[j];
      ++sources[i].cursor;
      const auto& f=line.original;
      auto count=remaining.find(f.account_id);
      if (count==remaining.end() || f.envelope.tenant_id!=scope_.tenant ||
          line.effective_lots>count->second ||
          bool(line.effective_lots)!=line.effective_price_ticks.has_value()) return false;
      if (!line.effective_lots) return true;
      count->second-=line.effective_lots;
      const auto at=prices.find({f.venue_id,f.instrument_id});
      const Key key{f.account_id,f.venue_id,f.instrument_id};
      if (at==prices.end() || !fill(key,*at->second,f.side,*line.effective_price_ticks,
          line.effective_lots,daily ? &work.at(key) : nullptr,i)) return false;
      return true;
    };
    if (order) {
      for (const auto& [i,j]:*order) if (!consume(i,j)) return false;
    } else {
      for (U j=0;j<cuts.front()->cut->lines.size();++j)
        if (!consume(0,j)) return false;
    }
    for (U i=0;i<cuts.size();++i) {
      if (sources[i].cursor!=cuts[i]->cut->lines.size()) return false;
      for (const auto& entry:sources[i].remaining) if (entry.second) return false;
    }
    for (auto& [key,pos]:positions_) {
      const auto [id,venue,instrument]=key;
      const auto at=prices.find({venue,instrument});
      if (at==prices.end() || pos.instrument!=at->second->instrument) return false;
      for (auto& layer:pos.fifo) {
        auto& total=daily ? ledgers_.at(key).history.back().row.mtm_pnl : cash_.at(id).unrealized;
        if (!pnl(total,pos,currencies_.at(id),layer.price,
                 at->second->price_ticks,layer.lots)) return false;
        if (daily) layer.price=at->second->price_ticks;
      }
      // All surviving lots now have one common cost. Keep one layer for
      // tomorrow, including when today's opening price equalled yesterday's mark.
      if (daily) while (pos.fifo.size()>1) {
        pos.fifo.front().lots+=pos.fifo.back().lots;
        pos.fifo.pop_back();
        --layers_;
      }
    }
    if (daily) {
      for (const auto& [key,x]:work) {
        const auto [id,venue,instrument]=key;
        auto& close=x.ledger->history.back();
        auto& row=close.row;
        if (x.prior_limit && (row.close_yesterday!=*x.prior_limit || row.close_today<x.protected_today ||
            (close.carry_side==Side::Buy ? close.opened_sell : close.opened_buy))) return false;
        const auto net=position(id,venue,instrument);
        if (!net || *net==INT64_MIN) return false;
        // A flat day can retain a single evidenced side for a later
        // inventory reinstatement. A mixed round trip leaves no such proof.
        if (*net) close.carry_side=*net<0 ? Side::Sell : Side::Buy;
        else {
          const bool buy=close.opened_buy || row.prior_lots>0;
          const bool sell=close.opened_sell || row.prior_lots<0;
          if (buy || sell) close.carry_side=buy==sell ? Side{} : (buy ? Side::Buy : Side::Sell);
        }
        const auto margin=close.terms.margin(magnitude(*net));
        if (!margin) return false;
        row.position=*net;
        row.used_margin=*margin;
      }
      return consolidate(1);
    }
    for (const auto& [id,t]:rates) {
      auto& x=cash_.at(id);
      if (!charge(x.used_margin,x.opened_lots-x.closed_lots,t->margin_per_lot)) return false;
      x.balance=x.opening_balance;
      if (!add(x.balance,x.realized) || !add(x.balance,-x.commission)) return false;
      x.equity=x.balance;
      if (!add(x.equity,x.unrealized)) return false;
      x.available=x.equity;
      if (!add(x.available,-x.used_margin) || !add(x.available,-x.frozen_margin) ||
          !add(x.available,-x.frozen_commission)) return false;
    }
    provisional_=preview;
    return true;
  }
};
} // namespace gtrader::execution_projection

#pragma once

#include <gtrader/execution_projection/memory_business_group_v1.hpp>
#include <algorithm>
#include <deque>
#include <map>
#include <tuple>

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
  // The simulator has a single one-lot stream per market and contract.
  // All currency values here are integer minor units. Missing close rates
  // forbid those actions. Zero, in contrast, is a valid approved fee.
  struct Tariff {
    U version{},account{},day{},fill_ticks{},risk_margin{},open_fee{};
    std::optional<U> close_today{},close_yesterday{};
    [[nodiscard]] U reserve_fee() const noexcept {
      return std::max({open_fee,close_today.value_or(0),close_yesterday.value_or(0)});
    }
    [[nodiscard]] bool valid() const noexcept {
      return version && account && day && fill_ticks>1 && fill_ticks<INT64_MAX && risk_margin &&
          risk_margin<=INT64_MAX && reserve_fee()<=INT64_MAX-risk_margin;
    }
    bool operator==(const Tariff&) const=default;
  };
  enum class Rounding { HalfUp,HalfEven,Truncate };
  struct DayEnd {
    Tariff tariff;
    U numerator{},denominator{}; // Exact per-lot settlement margin in minor units.
    Rounding rounding{};
    bool operator==(const DayEnd&) const=default;
    [[nodiscard]] std::optional<I> margin(U lots) const noexcept {
      if (!numerator || !denominator) return {};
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
  // Daily settlement has already certified one fill price per contract/day.
  // No execution rows, active account references or writer pins are retained.
  static constexpr std::size_t revision_limit=512;
  static constexpr I position_limit=1'000'000'000;
  struct Close {
    U first{},through{},segments{};
    DayEnd terms;
    Statement row;
  };
  struct RevisionDay {
    U through{},previous_version{};
    DayEnd terms;
    I mark_ticks{};
    I adjustment{}; // signed change to this day's closing inventory, at the mark
  };
  [[nodiscard]] std::span<const Close> closings() const noexcept { return closings_; }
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
  explicit RollingAccountsV1(U max_open_layers=UINT64_MAX):limit_(max_open_layers) {}

  // Call only after explicit finality, including closure of corrections.
  // Rebuild from a preceding checkpoint for any restatement.
  [[nodiscard]] bool apply(const Replay::Projection& p,std::span<const Mark> marks) {
    return !statement_ && !provisional_ && append(p,marks,false);
  }
  // Caller proves the cross-batch ordering. Index pairs are zero-based and
  // include reversed lines. Check coverage and per-source ordering in O(cuts)
  // cursor space, without duplicating the execution histories.
  [[nodiscard]] bool apply_ordered(std::span<const Replay::Projection* const> cuts,
      std::span<const Mark> marks,std::span<const std::pair<U,U>> line_order) {
    return !statement_ && !provisional_ && append_many(cuts,marks,false,line_order);
  }
  // A daily cut is distinct from an arbitrary intermediate projection. The
  // owner supplies every segment since the last approved cutoff in order,
  // including any post-cutoff tail still carrying the previous venue date.
  [[nodiscard]] bool settle_day(std::span<const Replay::Projection* const> cuts,
      std::span<const Mark> marks,std::span<const std::pair<U,U>> line_order,
      const DayEnd& end,U protected_today=0) {
    if (provisional_ || !end.tariff.valid() || marks.size()!=1 || cuts.empty() ||
        !cuts.back() || !cuts.back()->cut ||
        cuts.back()->cut->trading_day!=end.tariff.day ||
        (day_ && (!statement_ || end.tariff.day<=day_))) return false;
    return append_many(cuts,marks,false,line_order,&end,protected_today);
  }
  // Cold reconstruction of a complete suffix. Only its first day may change
  // terms or add a signed adjustment. Derive inventory from the original
  // fills, prior carry and the audited adjustment, never a replacement total.
  [[nodiscard]] std::shared_ptr<const RollingAccountsV1> revised(
      U expected,std::span<const RevisionDay> changes) const try {
    if (runtime::HotPathIoScopeV1::active() || provisional_ || !long_only_ ||
        !statement_ || expected!=revision_ || revision_==UINT64_MAX || changes.empty() ||
        changes.size()>closings_.size() || cash_.size()!=1) return {};
    auto next=std::make_shared<RollingAccountsV1>(*this);
    if (!next->restate(changes)) return {};
    ++next->revision_;
    return next;
  } catch (...) { return {}; }
  // Use on a copy. Disjoint provisional batches accumulate reservations.
  // Discard that copy and replay from final state on any update or release.
  [[nodiscard]] bool preview(const Replay::Projection& p,std::span<const Mark> marks) {
    return !statement_ && append(p,marks,true);
  }

private:
  struct Layer { I price; U lots; U opened_on{}; };
  struct Position {
    contracts::InstrumentV1 instrument;
    Side side{};
    std::deque<Layer> fifo;
  };
  using Key=std::tuple<U,U,U>; // account, venue, instrument
  std::map<Key,Position> positions_;
  std::map<U,Account> cash_;
  std::map<U,contracts::CurrencyV1> currencies_;
  runtime::ReplayScopeV1 scope_{};
  U day_{},layers_{},limit_;
  bool provisional_{};
  std::optional<Statement> statement_;
  std::vector<Close> closings_;
  contracts::InstrumentV1 daily_instrument_{};
  U revision_{};
  bool long_only_{true};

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

  // Fixed-price, one-lot, long FIFO simulation. In particular a later day's
  // actual fills never change when yesterday's settlement mark is corrected.
  bool restate(std::span<const RevisionDay> changes) {
    auto suffix=std::span(closings_).last(changes.size());
    const U id=cash_.begin()->first;
    const auto& unit=currencies_.at(id);
    Position long_side{daily_instrument_,Side::Buy,{}};
    const Statement* previous=nullptr;
    for (std::size_t i=0;i<changes.size();++i) {
      auto& close=suffix[i];
      auto& r=close.row;
      const auto& c=changes[i];
      const auto& t=c.terms.tariff;
      if (!t.valid() || t.account!=id || t.day!=r.day || t.fill_ticks!=close.terms.tariff.fill_ticks ||
          close.through!=c.through || c.previous_version!=r.version || c.mark_ticks<=0 ||
          c.terms.rounding!=close.terms.rounding ||
          (i && (c.terms!=close.terms || c.mark_ticks!=r.mark_ticks || c.adjustment)) ||
          (!i && c.terms==close.terms && c.mark_ticks==r.mark_ticks && !c.adjustment) ||
          c.adjustment < -position_limit || c.adjustment>position_limit ||
          r.position<0 || r.prior_lots<0 || r.close_yesterday>U(r.prior_lots) ||
          r.close_today>r.opened || (r.prior_lots && r.prior_ticks<=0)) return false;
      if (previous) {
        r.prior_lots=previous->position;
        r.opening=previous->balance;
        r.prior_ticks=previous->mark_ticks;
      }
      // An inventory correction takes effect *after* all original trades
      // have been marked. It earns no PnL and charges no trading fee today.
      // Later offsets are facts: never turn a close-yesterday into a
      // close-today (or a short open) just to fit a reduced carry.
      if (r.close_yesterday>U(r.prior_lots) || r.opened>U(INT64_MAX) ||
          !add(r.adjustment,c.adjustment) || r.adjustment < -position_limit ||
          r.adjustment>position_limit) return false;
      r.position=r.prior_lots-I(r.close_yesterday);
      if (!add(r.position,I(r.opened-r.close_today)) || !add(r.position,r.adjustment) ||
          r.position<0 || r.position>position_limit) return false;
      r.closed_pnl=r.mtm_pnl=r.commission=0;
      const auto margin=c.terms.margin(U(r.position));
      if (!margin || !charge(r.commission,r.opened,t.open_fee) ||
          (r.close_today && (!t.close_today || !charge(r.commission,r.close_today,*t.close_today))) ||
          (r.close_yesterday && (!t.close_yesterday ||
              !charge(r.commission,r.close_yesterday,*t.close_yesterday))) ||
          !pnl(r.closed_pnl,long_side,unit,r.prior_ticks,I(t.fill_ticks),r.close_yesterday) ||
          !pnl(r.mtm_pnl,long_side,unit,r.prior_ticks,c.mark_ticks,U(r.prior_lots)-r.close_yesterday) ||
          !pnl(r.mtm_pnl,long_side,unit,I(t.fill_ticks),c.mark_ticks,r.opened-r.close_today)) return false;
      r.mark_ticks=c.mark_ticks;
      r.version=t.version;
      r.used_margin=*margin;
      r.balance=r.opening;
      I profit=r.closed_pnl;
      if (!add(profit,r.mtm_pnl) || !add(r.balance,profit) || !add(r.balance,-r.commission)) return false;
      r.available=r.balance;
      if (!add(r.available,-r.used_margin)) return false;
      close.terms=c.terms;
      previous=&r;
    }
    const auto& last=suffix.back().row;
    const auto& m=daily_instrument_;
    const Key key{id,m.venue_id,m.instrument_id};
    if (position(id,m.venue_id,m.instrument_id)!=statement_->position ||
        positions_.size()!=std::size_t(statement_->position!=0) ||
        layers_!=positions_.size() || (last.position && !limit_)) return false;
    // All surviving and adjusted lots have exactly one common marked cost.
    positions_.clear();
    layers_=0;
    if (last.position) {
      positions_.emplace(key,Position{m,Side::Buy,{{last.mark_ticks,U(last.position),last.day}}});
      ++layers_;
    }
    auto& x=cash_.at(id);
    if (x.frozen_margin || x.frozen_commission) return false;
    // Carry cumulative lot counters. Money columns describe the tip day only.
    x.opening_balance=last.opening;
    x.realized=last.closed_pnl;
    if (!add(x.realized,last.mtm_pnl)) return false;
    x.unrealized=0;
    x.commission=last.commission;
    x.used_margin=last.used_margin;
    x.balance=x.equity=last.balance;
    x.available=last.available;
    statement_=last;
    return true;
  }

  bool fill(const Key& key,const Mark& mark,Side side,I price,U lots,const DayEnd* end,
            std::optional<U> prior_limit) {
    const U id=std::get<0>(key);
    auto& account=cash_.at(id);
    const auto& currency=currencies_.at(id);
    if (mark.instrument.quote_currency_id!=currency.id ||
        (side!=Side::Buy && side!=Side::Sell) || price<=0) return false;
    auto& pos=positions_[key];
    if (!pos.fifo.empty() && pos.instrument!=mark.instrument) return false;
    while (lots && !pos.fifo.empty() && pos.side!=side) {
      const bool today_only=prior_limit && statement_->close_yesterday==*prior_limit;
      auto& first=today_only ? pos.fifo.back() : pos.fifo.front();
      if (today_only && first.opened_on!=end->tariff.day) return false;
      const U n=std::min(lots,first.lots);
      if (!pnl(account.realized,pos,currency,first.price,price,n)) return false;
      if (end) {
        const bool today=first.opened_on==end->tariff.day;
        const auto& rate=today?end->tariff.close_today:end->tariff.close_yesterday;
        if (!rate || !charge(account.commission,n,*rate)) return false;
        (today?statement_->close_today:statement_->close_yesterday)+=n;
      }
      if (n>UINT64_MAX-account.closed_lots) return false;
      account.closed_lots+=n;
      lots-=n;
      first.lots-=n;
      if (!first.lots) {
        if (today_only) pos.fifo.pop_back();
        else pos.fifo.pop_front();
        --layers_;
      }
    }
    if (lots) {
      if (lots>UINT64_MAX-account.opened_lots) return false;
      if (end) {
        if (side!=Side::Buy) long_only_=false;
        if (!charge(account.commission,lots,end->tariff.open_fee)) return false;
        statement_->opened+=lots;
      }
      account.opened_lots+=lots;
      pos.side=side;
      pos.instrument=mark.instrument;
      const U opened_on=end?end->tariff.day:0;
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
  using Order=std::optional<std::span<const std::pair<U,U>>>;
  bool append_many(std::span<const Replay::Projection* const> cuts,
      std::span<const Mark> marks,bool preview,Order order,const DayEnd* end=nullptr,
      U protected_today=0) try {
    if (runtime::HotPathIoScopeV1::active() || cuts.empty()) return false;
    auto next=*this;
    if (end) {
      const auto& t=end->tariff;
      Statement next_day{};
      next_day.day=t.day;
      next_day.version=t.version;
      next_day.mark_ticks=marks.front().price_ticks;
      if (statement_) {
        next_day.prior_ticks=statement_->mark_ticks;
        next_day.prior_lots=statement_->position;
        auto& x=next.cash_.at(t.account);
        x.opening_balance=x.balance;
        x.realized=x.commission=0;
      }
      next.statement_=next_day;
    }
    if (!next.calculate(cuts,marks,preview,order,end,protected_today)) return false;
    if (end) {
      if (statement_ && daily_instrument_!=marks.front().instrument) return false;
      next.daily_instrument_=marks.front().instrument;
      auto& rows=next.closings_;
      if (rows.size()==revision_limit) rows.erase(rows.begin());
      rows.push_back({cuts.front()->cut->origin.cut.scope.generation,
                      next.scope_.generation,cuts.size(),*end,*next.statement_});
    }
    *this=std::move(next);
    return true;
  } catch (const std::exception&) { return false; }

  using Counts=std::map<U,U>;
  using Terms=std::map<U,const Replay::Funding*>;
  bool stage(const Replay::JointHandoff& cut,bool preview,Counts& remaining,Terms& rates,const DayEnd* end) {
    const auto group=cut.origin.cut.scope;
    if (!group.valid() || cut.origin.cut.first_loss || !cut.trading_day ||
        cut.trading_day<day_ || group.generation<=scope_.generation ||
        (day_ && (group.tenant!=scope_.tenant || group.partition!=scope_.partition)) ||
        cut.accounts.empty() || cut.projection_version!=2) return false;
    for (const auto& a:cut.accounts) {
      const auto& t=a.terms;
      const auto& c=a.cash;
      if (t.group!=group || !t.account || !t.currency.valid() ||
          !remaining.emplace(t.account,c.filled_lots).second ||
          (!preview && c.working_lots)) return false;
      const auto [rate,inserted]=rates.emplace(t.account,&t);
      const auto& first=*rate->second;
      if (!inserted && (t.opening_balance!=first.opening_balance ||
          t.margin_per_lot!=first.margin_per_lot || t.fee_per_lot!=first.fee_per_lot))
        return false;
      if (!day_) {
        if (t.opening_balance>U(INT64_MAX)) return false;
        cash_[t.account].opening_balance=I(t.opening_balance);
        currencies_.emplace(t.account,t.currency);
      }
      if (!cash_.contains(t.account) || currencies_.at(t.account)!=t.currency) return false;
      auto& x=cash_.at(t.account);
      x.unrealized=x.used_margin=0;
      if (end && (cut.accounts.size()!=1 || t.account!=end->tariff.account ||
          t.margin_per_lot!=end->tariff.risk_margin || t.fee_per_lot!=end->tariff.reserve_fee()))
        return false;
      if ((!end && !charge(x.commission,c.filled_lots,t.fee_per_lot)) ||
          !charge(x.frozen_margin,c.working_lots,t.margin_per_lot) ||
          !charge(x.frozen_commission,c.working_lots,t.fee_per_lot)) return false;
    }
    if (remaining.size()!=cash_.size()) return false;
    scope_=group;
    day_=cut.trading_day;
    return true;
  }

  bool calculate(std::span<const Replay::Projection* const> cuts,
      std::span<const Mark> marks,bool preview,Order order,const DayEnd* end,U protected_today) {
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
          !stage(*cuts[i]->cut,preview,sources[i].remaining,rates,end)) return false;
    }
    // Existing close-today fills survive later increases to yesterday's
    // inventory. Every one-lot sell here has the same certified fill price.
    // Apply the maximum remaining prior closes first, preserving the actual
    // offset totals as well as the sufficiency of the prefix's open lots.
    std::optional<U> prior_limit;
    if (protected_today) {
      if (!end || !long_only_ || statement_->prior_lots<0) return false;
      U sells=0;
      for (const auto* p:cuts)
        for (const auto& line:p->cut->lines)
          if (line.effective_lots && line.original.side==Side::Sell) ++sells;
      if (sells<protected_today) return false;
      prior_limit=std::min(sells-protected_today,U(statement_->prior_lots));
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
      if (end && (U(*line.effective_price_ticks)!=end->tariff.fill_ticks || line.effective_lots!=1))
        return false;
      count->second-=line.effective_lots;
      const auto at=prices.find({f.venue_id,f.instrument_id});
      if (at==prices.end() || !fill({f.account_id,f.venue_id,f.instrument_id},
          *at->second,f.side,*line.effective_price_ticks,line.effective_lots,end,prior_limit)) return false;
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
    if (prior_limit && (!long_only_ || statement_->close_yesterday!=*prior_limit ||
        statement_->close_today<protected_today)) return false;
    for (auto& [key,pos]:positions_) {
      const auto [id,venue,instrument]=key;
      const auto at=prices.find({venue,instrument});
      if (at==prices.end() || pos.instrument!=at->second->instrument) return false;
      for (auto& layer:pos.fifo) {
        if (!pnl(cash_.at(id).unrealized,pos,currencies_.at(id),layer.price,
                 at->second->price_ticks,layer.lots)) return false;
        if (end) layer.price=at->second->price_ticks;
      }
      // All surviving lots now have one common cost. Keep one layer for
      // tomorrow, including when today's opening price equalled yesterday's mark.
      if (end) while (pos.fifo.size()>1) {
        pos.fifo.front().lots+=pos.fifo.back().lots;
        pos.fifo.pop_back();
        --layers_;
      }
    }
    for (const auto& [id,t]:rates) {
      auto& x=cash_.at(id);
      if (end) {
        auto& row=*statement_;
        const auto& instrument=marks.front().instrument;
        const auto net=position(id,instrument.venue_id,instrument.instrument_id);
        if (!net || *net==INT64_MIN) return false;
        // Inventory adjustments change exposure, never execution counters.
        const auto margin=end->margin(U(*net<0 ? -*net : *net));
        if (!margin) return false;
        row.position=*net;
        row.opening=x.opening_balance;
        row.closed_pnl=x.realized;
        row.mtm_pnl=x.unrealized;
        row.commission=x.commission;
        row.used_margin=x.used_margin=*margin;
        if (!add(x.realized,x.unrealized)) return false;
        x.unrealized=0;
      } else if (!charge(x.used_margin,x.opened_lots-x.closed_lots,t->margin_per_lot)) return false;
      x.balance=x.opening_balance;
      if (!add(x.balance,x.realized) || !add(x.balance,-x.commission)) return false;
      x.equity=x.balance;
      if (!add(x.equity,x.unrealized)) return false;
      x.available=x.equity;
      if (!add(x.available,-x.used_margin) || !add(x.available,-x.frozen_margin) ||
          !add(x.available,-x.frozen_commission)) return false;
      if (end) {
        statement_->balance=x.balance;
        statement_->available=x.available;
      }
    }
    provisional_=preview;
    return true;
  }
};
} // namespace gtrader::execution_projection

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
    return !provisional_ && append(p,marks,false);
  }
  // Caller proves the cross-batch ordering. Index pairs are zero-based and
  // include reversed lines. Check coverage and per-source ordering in O(cuts)
  // cursor space, without duplicating the execution histories.
  [[nodiscard]] bool apply_ordered(std::span<const Replay::Projection* const> cuts,
      std::span<const Mark> marks,std::span<const std::pair<U,U>> line_order) {
    return !provisional_ && append_many(cuts,marks,false,line_order);
  }
  // Use on a copy. Disjoint provisional batches accumulate reservations.
  // Discard that copy and replay from final state on any update or release.
  [[nodiscard]] bool preview(const Replay::Projection& p,std::span<const Mark> marks) {
    return append(p,marks,true);
  }

private:
  struct Layer { I price; U lots; };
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

  bool fill(const Key& key,const Mark& mark,Side side,I price,U lots) {
    const U id=std::get<0>(key);
    auto& account=cash_.at(id);
    const auto& currency=currencies_.at(id);
    if (mark.instrument.quote_currency_id!=currency.id ||
        (side!=Side::Buy && side!=Side::Sell) || price<=0) return false;
    auto& pos=positions_[key];
    if (!pos.fifo.empty() && pos.instrument!=mark.instrument) return false;
    while (lots && !pos.fifo.empty() && pos.side!=side) {
      auto& first=pos.fifo.front();
      const U n=std::min(lots,first.lots);
      if (!pnl(account.realized,pos,currency,first.price,price,n)) return false;
      account.closed_lots+=n; // bounded by cumulative opens
      lots-=n;
      first.lots-=n;
      if (!first.lots) {
        pos.fifo.pop_front();
        --layers_;
      }
    }
    if (lots) {
      if (lots>UINT64_MAX-account.opened_lots) return false;
      account.opened_lots+=lots;
      pos.side=side;
      pos.instrument=mark.instrument;
      if (!pos.fifo.empty() && pos.fifo.back().price==price) pos.fifo.back().lots+=lots;
      else {
        if (layers_==limit_) return false;
        pos.fifo.push_back({price,lots});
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
      std::span<const Mark> marks,bool preview,Order order) try {
    if (runtime::HotPathIoScopeV1::active() || cuts.empty()) return false;
    auto next=*this;
    if (!next.calculate(cuts,marks,preview,order)) return false;
    *this=std::move(next);
    return true;
  } catch (const std::bad_alloc&) { return false; }

  using Counts=std::map<U,U>;
  using Terms=std::map<U,const Replay::Funding*>;
  bool stage(const Replay::JointHandoff& cut,bool preview,Counts& remaining,Terms& rates) {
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
      if (!charge(x.commission,c.filled_lots,t.fee_per_lot) ||
          !charge(x.frozen_margin,c.working_lots,t.margin_per_lot) ||
          !charge(x.frozen_commission,c.working_lots,t.fee_per_lot)) return false;
    }
    if (remaining.size()!=cash_.size()) return false;
    scope_=group;
    day_=cut.trading_day;
    return true;
  }

  bool calculate(std::span<const Replay::Projection* const> cuts,
      std::span<const Mark> marks,bool preview,Order order) {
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
          !stage(*cuts[i]->cut,preview,sources[i].remaining,rates)) return false;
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
      if (at==prices.end() || !fill({f.account_id,f.venue_id,f.instrument_id},
          *at->second,f.side,*line.effective_price_ticks,line.effective_lots)) return false;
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
    for (const auto& [key,pos]:positions_) {
      const auto [id,venue,instrument]=key;
      const auto at=prices.find({venue,instrument});
      if (at==prices.end() || pos.instrument!=at->second->instrument) return false;
      for (const auto& layer:pos.fifo)
        if (!pnl(cash_.at(id).unrealized,pos,currencies_.at(id),layer.price,
                 at->second->price_ticks,layer.lots)) return false;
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

#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace gtrader::execution_projection::family_detail {
using U = std::uint64_t;
using I = std::int64_t;

inline bool credit(I& balance,I value) {
  if ((value>0 && balance>INT64_MAX-value) ||
      (value<0 && balance<INT64_MIN-value)) return false;
  balance+=value;
  return true;
}

// Private day book. Up to three fill events per command on average (initial,
// intermediate and final), plus one split per admitted close. Never grow
// storage inside the guarded owner. Keep execution order across cancellations.
class DayInventory {
  struct Parcel {
    U account,instrument,route,version,hedge,sell,multiplier,lots,claim;
    I value,margin;
    U overnight;
    // Local to the instrument's venue. Splitting preserves the cut row.
    // New fills, including partial fills of an old order, start untagged.
    U cut_row{};
    I take(U n) {
      const auto count=static_cast<I>(lots),part=static_cast<I>(n);
      // At most 999999999 lots. Keep indivisible minor units on the remainder.
      const auto released=margin/count*part+(margin%count)*part/count;
      margin-=released;
      lots-=n;
      return released;
    }
  };
  std::vector<Parcel> entries;
  template<class Order>
  static bool matches(const Parcel& p,const Order& x) {
    return p.lots && !p.claim && p.account==x.account && p.instrument==x.instrument &&
           p.route==x.route && p.version==x.counter_version && p.hedge==x.hedge &&
           p.sell!=x.sell && p.multiplier==x.multiplier;
  }
public:
  DayInventory() { entries.reserve(4*256); }

  // Cold checkpoint only. Consumed entries may still occupy storage.
  template<class Visit>
  bool visit_open(Visit visit) const {
    for (const auto& p:entries)
      if (p.lots && !visit(p)) return false;
    return true;
  }

  template<class Visit>
  void update_open(Visit visit) {
    for (auto& p:entries) if (p.lots) visit(p);
  }

  U carry_lots(U account,U instrument) const {
    U total{};
    for (const auto& p:entries)
      if (p.overnight && p.account==account && p.instrument==instrument) total+=p.lots;
    return total;
  }

  template<class Order>
  bool reserve(const Order& x,U claim) {
    U free=0;
    for (const auto& p:entries) if (matches(p,x)) free+=p.lots;
    if (free<x.lots) return false;
    U left=x.lots;
    for (auto it=entries.begin();it!=entries.end();++it) {
      if (!matches(*it,x)) continue;
      if (it->lots>left) {
        if (entries.size()==entries.capacity()) return false;
        auto split=*it;
        split.lots=left;
        split.margin=it->take(left);
        split.claim=claim;
        entries.insert(it,split);
        return true;
      }
      it->claim=claim;
      left-=it->lots;
      if (!left) return true;
    }
    return false;
  }

  template<class Order>
  bool settle(const Order& x,U claim,U previous,I prior_margin,I& released,I& pnl) {
    U delta=x.filled-previous;
    if (!x.closing) {
      if (!delta) return true;
      if (entries.size()==entries.capacity()) return false;
      entries.push_back({x.account,x.instrument,x.route,x.counter_version,x.hedge,x.sell,
                         x.multiplier,delta,0,x.value,x.filled_margin-prior_margin,x.overnight});
      return true;
    }
    for (auto& p:entries) {
      if (p.claim!=claim) continue;
      if (delta && p.lots) {
        const auto n=std::min(delta,p.lots);
        const I gain=p.sell ? p.value-x.value : x.value-p.value;
        if (gain>INT64_MAX/static_cast<I>(n) || gain<INT64_MIN/static_cast<I>(n) ||
            !credit(pnl,gain*static_cast<I>(n)) || !credit(released,p.take(n))) return false;
        delta-=n;
      }
      if (x.cancel) p.claim=0;
    }
    return !delta;
  }
};
} // namespace gtrader::execution_projection::family_detail

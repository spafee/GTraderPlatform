#include <gtrader/execution_projection/counter_parent_allocation_v1.hpp>
#include <gtrader/execution_projection/counter_recovery_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <iterator>
#include <numeric>
#include <set>
#include <string_view>
#include <utility>

namespace gtrader::execution_projection {
using Allocation=CounterParentAllocationV1;
namespace {
using Word=Allocation::Word;
using Status=CounterOrderStatusV1;
using Share=Allocation::Share;

// Draw only positive, unambiguous shares from an existing budget. Both
// installation and execution use the same per-parent conservation rule.
std::optional<Word> draw(std::span<const Share> shares,std::map<Word,Word>& available,
                         Word count=1) {
  if (!count) return {};
  Word total=0,previous=0;
  for (const auto& share:shares) {
    const auto it=available.find(share.parent_id);
    if (!share.lots || share.parent_id<=previous || it==available.end() ||
        share.lots>it->second/count || share.lots>UINT64_MAX-total) return {};
    previous=share.parent_id;
    it->second-=share.lots*count;
    total+=share.lots;
  }
  if (!total) return {};
  return total;
}

bool identifier(std::string_view id,std::size_t size) {
  return id.size()<=size && id.find_first_not_of(' ')!=std::string_view::npos &&
         id.find('\0')==std::string_view::npos;
}

bool valid(const Allocation::Order& row) {
  if (!row.lots || row.filled>row.lots || !identifier(row.order_ref,12) ||
      ((!row.order_sys_id.empty() || row.status!=Status::Rejected) &&
        !identifier(row.order_sys_id,20))) return false;
  switch (row.status) {
    case Status::Working: return row.working && row.working==row.lots-row.filled;
    case Status::Filled: return !row.working && row.filled==row.lots;
    case Status::Rejected: return !row.working && !row.filled;
    case Status::Cancelled: return !row.working && row.filled<row.lots;
  }
  return false;
}

// Unfilled lots (including cancelled lots) are another destination for
// unused capacity. With two positive parent balances and two destinations,
// exchanging one lot between them gives another feasible allocation.
bool resolve(std::span<const CounterTradeV1* const> missing,std::map<Word,Word>& unused,
             Allocation::Projection& result) {
  if (missing.empty()) return true;
  std::vector<Share> balances;
  for (const auto& [id,lots]:unused)
    if (lots) balances.push_back({id,lots});
  if (balances.size()!=1) {
    // A sole missing fill must consume every last balance, leaving no slack.
    if (missing.size()!=1 || draw(balances,unused)!=missing.front()->lots) return false;
    result.trades.at(missing.front()->trade_id)=std::move(balances);
    return true;
  }
  for (const auto* t:missing) {
    auto& shares=result.trades.at(t->trade_id);
    shares.push_back({balances.front().parent_id,t->lots});
    if (draw(shares,unused)!=t->lots) return false;
  }
  return true;
}
} // namespace

Allocation::CounterParentAllocationV1(std::span<const Parent> parents,
                                       std::vector<IssuedChild> children)
    :parents_(parents.begin(),parents.end()),children_(std::move(children)) {}

std::shared_ptr<const Allocation> Allocation::make(std::span<const Parent> parents,
                                                    std::span<const Child> children) {
  if (runtime::HotPathIoScopeV1::active() || parents.empty() || children.empty()) return {};
  std::map<Word,CounterStrategyInstanceV1> identities;
  const auto known=[&](const CounterStrategyInstanceV1& id) {
    if (!id.strategy || !id.instance || !id.revision) return false;
    return identities.emplace(id.instance,id).first->second==id;
  };
  std::map<Word,Word> available;
  Word previous=0;
  for (const auto& p:parents) {
    if (p.parent_id<=previous || !p.target_lots || !known(p.owner)) return {};
    available.emplace(p.parent_id,p.target_lots);
    previous=p.parent_id;
  }
  std::vector<IssuedChild> issued;
  issued.reserve(children.size());
  for (const auto& c:children) {
    if (!c.count || c.count-1>UINT64_MAX-c.slot || !known(c.route)) return {};
    if (!issued.empty()) {
      const auto& prior=issued.back().terms;
      if (c.slot<=prior.slot || c.slot-prior.slot<prior.count) return {};
    }
    const auto total=draw(c.shares,available,c.count);
    if (!total) return {};
    // Shares 6:4 have a smallest integer bundle of 3:2 (five lots).
    // Derive this once from the plan outside the report path.
    Word divisor=0;
    for (const auto& s:c.shares) divisor=std::gcd(divisor,s.lots);
    issued.push_back({c,*total,*total/divisor});
  }
  return std::shared_ptr<const Allocation>(new const Allocation(parents,std::move(issued)));
}

bool Allocation::fits(const CounterStrategyDirectoryV1& directory,
                      std::optional<Word> lots) const noexcept {
  if (runtime::HotPathIoScopeV1::active() || !directory.range().pooled) return false;
  const auto slots=directory.range().slots;
  for (const auto& p:parents_) if (!directory.contains(p.owner)) return false;
  for (const auto& c:children_)
    if (c.terms.slot>=slots || c.terms.count>slots-c.terms.slot ||
        (lots && c.lots!=*lots) || !directory.contains(c.terms.route)) return false;
  return true;
}

std::string Allocation::binding() const {
  if (runtime::HotPathIoScopeV1::active()) return {};
  std::string bytes="CPA1";
  const auto put=[&](Word x) {
    for (int n=56;n>=0;n-=8) bytes.push_back(static_cast<char>((x>>n)&255));
  };
  const auto identity=[&](const CounterStrategyInstanceV1& id) {
    put(id.strategy); put(id.instance); put(id.revision);
  };
  put(parents_.size());
  for (const auto& p:parents_) {
    put(p.parent_id); identity(p.owner); put(p.target_lots);
  }
  put(children_.size());
  for (const auto& c:children_) {
    put(c.terms.slot); put(c.terms.count); identity(c.terms.route); put(c.terms.shares.size());
    for (const auto& s:c.terms.shares) { put(s.parent_id); put(s.lots); }
  }
  return bytes;
}

const Allocation::IssuedChild* Allocation::find(Word slot) const noexcept {
  const auto it=std::upper_bound(children_.begin(),children_.end(),slot,
      [](Word index,const IssuedChild& c) { return index<c.terms.slot; });
  if (it==children_.begin()) return nullptr;
  const auto& c=*std::prev(it);
  return slot-c.terms.slot<c.terms.count ? &c : nullptr;
}

const Allocation::Child* Allocation::child(Word slot) const noexcept {
  const auto* c=find(slot);
  return c ? &c->terms : nullptr;
}

bool Allocation::allows(Word slot,CounterStrategyInstanceV1 route,Word lots) const noexcept {
  const auto* c=find(slot);
  return c && c->terms.route==route && c->lots==lots;
}

std::optional<Allocation::Projection> Allocation::project(std::span<const Order> orders,
    std::span<const CounterTradeV1> trades,std::span<const Evidence> evidence,Working* working) const {
  return project_impl(orders,trades,evidence,working,nullptr);
}

std::optional<Allocation::Projection> Allocation::project_impl(std::span<const Order> orders,
    std::span<const CounterTradeV1> trades,std::span<const Evidence> evidence,
    Working* working,ExactPartials* shared) const {
  if (runtime::HotPathIoScopeV1::active() || evidence.size()>trades.size()) return {};
  Projection result;
  Working partial;
  for (const auto& p:parents_)
    result.parents.emplace(p.parent_id,State{p,0,0,p.target_lots});

  // All indexes borrow keys only for this cold call. Repeated query rows
  // count once, but conflicting duplicates invalidate the entire projection.
  std::map<std::string_view,const Evidence*> proofs;
  for (const auto& proof:evidence)
    if (!proof.trade || !proofs.emplace(proof.trade->trade_id,&proof).second) return {};
  std::map<std::string_view,const CounterTradeV1*> seen;
  std::map<std::string_view,std::vector<const CounterTradeV1*>> executions;
  for (const auto& t:trades) {
    if (!identifier(t.trade_id,20) || !t.lots || t.price_ticks<=0 ||
        !t.regular_open_speculative || (t.side!=contracts::Side::Buy &&
                                       t.side!=contracts::Side::Sell)) return {};
    const auto [it,inserted]=seen.emplace(t.trade_id,&t);
    if (inserted) executions[t.order_ref].push_back(&t);
    else if (*it->second!=t) return {};
  }

  std::set<Word> slots;
  std::set<std::string_view> references,venue;
  for (const auto& order:orders) {
    const auto* issued=find(order.slot);
    if (!issued || issued->terms.route!=order.route || issued->lots!=order.lots ||
        !valid(order) || !slots.insert(order.slot).second ||
        !references.insert(order.order_ref).second ||
        (!order.order_sys_id.empty() && !venue.insert(order.order_sys_id).second)) return {};
    const auto& child=issued->terms;
    std::map<Word,Word> unused;
    for (const auto& s:child.shares) unused.emplace(s.parent_id,s.lots);
    std::vector<const CounterTradeV1*> missing;
    bool proportional=true;
    Word pending=order.filled;
    if (const auto group=executions.find(order.order_ref);group!=executions.end()) {
      for (const auto* t:group->second) {
        if (t->order_sys_id!=order.order_sys_id || t->lots>pending) return {};
        pending-=t->lots;
        const auto proof=proofs.find(t->trade_id);
        if (proof!=proofs.end() && (*proof->second->trade!=*t ||
            proof->second->shares.size()>child.shares.size())) return {};
        std::span<const Share> shares;
        if (issued->exact(t->lots)) {
          if (shared && t->lots==order.lots) shares=child.shares;
          else {
            auto& split=shared ? (*shared)[{child.slot,t->lots}] : result.trades[t->trade_id];
            if (split.empty()) {
              split.reserve(child.shares.size());
              for (const auto& s:child.shares)
                split.push_back({s.parent_id,issued->portion(s,t->lots)});
            }
            shares=split;
          }
          if (proof!=proofs.end() && !std::ranges::equal(proof->second->shares,shares)) return {};
        } else {
          proportional=false;
          auto& split=result.trades[t->trade_id];
          if (proof==proofs.end()) {
            missing.push_back(t);
            continue;
          }
          split=proof->second->shares;
          shares=split;
        }
        if (proof!=proofs.end()) proofs.erase(proof);
        if (draw(shares,unused)!=t->lots) return {};
      }
      executions.erase(group);
    }
    if (pending || !resolve(missing,unused,result)) return {};
    // Exact partials keep the original ratio. In a recovery the existing
    // per-order cap suffices until a nonintegral fill needs reconciliation.
    if (working && order.working && order.filled && child.shares.size()>1 &&
        (!shared || !proportional)) {
      auto& rest=partial[order.slot];
      rest.reserve(child.shares.size());
      for (const auto& share:child.shares) rest.push_back(unused.at(share.parent_id));
    }
    // Every planned lot is counted exactly once. Cancelled and rejected
    // residuals go back to remaining demand, never to a new command.
    for (const auto& s:child.shares) {
      const auto rest=unused.at(s.parent_id);
      const auto filled=s.lots-rest,working=order.working ? rest : 0;
      auto& state=result.parents.at(s.parent_id);
      if (filled+working>state.remaining) return {};
      state.filled+=filled;
      state.working+=working;
      state.remaining-=filled+working;
    }
  }
  if (!proofs.empty() || !executions.empty()) return {};
  if (working) *working=std::move(partial);
  return result;
}

bool Allocation::exact_fill(Word slot,Word lots) const noexcept {
  const auto* issued=find(slot);
  return issued && issued->exact(lots);
}

bool Allocation::attribute(Word slot,Word lots,Working& working) const noexcept {
  const auto* issued=find(slot);
  if (!issued || !lots || lots>issued->lots) return false;
  const auto& shares=issued->terms.shares;
  if (shares.size()==1) return true;
  if (lots==issued->lots) return !working.contains(slot);
  const bool exact=issued->exact(lots);
  const auto it=working.find(slot);
  // Children untouched at the cut start in exact proportions. As long
  // as every later fill is exact, the unfilled balance stays proportional.
  // The first nonintegral fill has multiple destinations and cannot be guessed.
  if (it==working.end()) return exact;
  auto& rest=it->second;
  if (rest.size()!=shares.size()) return false;
  if (exact) {
    const auto debit=[&](std::size_t i) {
      return issued->portion(shares[i],lots);
    };
    for (std::size_t i=0;i<rest.size();++i) if (debit(i)>rest[i]) return false;
    for (std::size_t i=0;i<rest.size();++i) rest[i]-=debit(i);
    return true;
  }
  // With prior nonproportional assignments a single parent may remain,
  // or this fill may consume all balances. Otherwise evidence is required.
  Word available=0;
  std::size_t positive=0;
  for (auto amount:rest) {
    available+=amount;
    positive+=amount!=0;
  }
  if (available<lots || (available!=lots && positive!=1)) return false;
  for (auto& amount:rest) if (amount) amount=available-lots;
  return true;
}

} // namespace gtrader::execution_projection

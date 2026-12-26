#pragma once
#include <gtrader/execution_projection/continuous_counter_v1.hpp>
#include <map>
#include <set>
#include <thread>

namespace gtrader::execution_projection::counter {

// Cold route installation. Every adapter shares ONE capital authority.
// Pointers returned by attach stay stable for this controller's lifetime.
// All calls (including native callbacks) are serialized on the owner.
class CounterRoutesV1 final {
  using Owner=ContinuousTradingV1;
  using Risk=CounterPositionRiskV1;
  using Config=BusinessGroupConfigV1;
  using Funding=MemoryBusinessGroupV1::Replay::Funding;
public:
  struct Route {
    Binding binding;
    std::size_t query_rows{},fill_budget{};
    Offset offset{Offset::Open};
    Risk::Initial initial{};
  };
private:
  struct Inventory {
    std::vector<std::size_t> lanes;
    std::shared_ptr<Risk> risk;
  };
  struct Renewal {
    std::vector<Scope> scopes;
    runtime::FixedIndexV1<3> index;
  };
  struct Segment {
    Config config;
    CounterSegmentV1 gate;
    std::vector<std::unique_ptr<CounterRouteEndpointV1>> adapters;
    std::vector<Renewal> prepared;
    std::vector<std::shared_ptr<CounterSessionIdsV1>> ids;
    explicit Segment(Config c):config(std::move(c)),adapters(config.partitions.size()) {
      gate.issued.reserve(adapters.size());
    }
  };
  std::shared_ptr<Owner> owner_;
  const std::thread::id owner_thread_{std::this_thread::get_id()};
  std::unique_ptr<CounterNativeNumbersV1> numbers_;
  std::shared_ptr<CounterCaptureV1> capture_;
  std::map<U,Funding> terms_;
  void bind(U now) {
    if (!capture_) return;
    const auto& c=segments_[active_]->config;
    capture_->day=c.partitions.front().scope.trading_day;
    for (std::size_t i=0;i<routes_.size();++i) {
      const auto& s=c.partitions[i].scope;
      capture_->bind(*owner_,*inventory_[book_[i]].risk,terms_.at(s.account_id),
          routes_[i].initial,i,c.group.generation,routes_[i].binding.vendor,c.partitions[i],now);
    }
  }
  std::vector<Route> routes_;
  std::vector<std::unique_ptr<Segment>> segments_;
  std::vector<Inventory> inventory_;
  std::vector<std::size_t> book_;
  std::size_t active_{},retained_{};
  std::map<U,unsigned char> stops_;
  CounterRoutesV1()=default;
  bool sessions(Segment& s) {
    std::map<std::tuple<Vendor,U,U>,std::vector<std::size_t>> keys;
    s.ids.resize(routes_.size());
    for (std::size_t i=0;i<routes_.size();++i) {
      const auto& b=routes_[i].binding;
      const auto& scope=s.config.partitions[i].scope;
      keys[{b.vendor,scope.account_id,scope.venue_session_id}].push_back(i);
    }
    for (const auto& entry:keys) {
      if (entry.second.size()==1) continue;
      std::size_t total=0;
      for (auto i:entry.second) {
        const auto& p=s.config.partitions[i];
        auto count=orders(p)*(2+p.correction_capacity)+routes_[i].fill_budget;
        if (count>SIZE_MAX-total) return false;
        total+=count;
      }
      const bool fix=std::get<0>(entry.first)==Vendor::Fix;
      if (fix && total>SIZE_MAX/4) return false;
      auto ids=std::make_shared<CounterSessionIdsV1>(total,fix);
      for (auto i:entry.second) s.ids[i]=ids;
    }
    return true;
  }
  static U orders(const BusinessPartitionV1& p) {
    return p.order_capacity ? p.order_capacity : p.strategy.max_sequence;
  }
  bool initialize(const Config& c,std::span<const Funding> funds) {
    using Key=std::array<U,3>;
    std::set<Key> streams;
    std::map<Key,std::size_t> groups;
    std::map<std::tuple<Vendor,Text,Text>,U> accounts;
    std::map<U,contracts::CurrencyV1> currencies;
    for (const auto& f:funds)
      if (f.group!=c.group || !currencies.emplace(f.account,f.currency).second) return false;
    for (std::size_t i=0;i<routes_.size();++i) {
      auto& route=routes_[i];
      const auto& p=c.partitions[i];
      const auto& b=route.binding;
      const auto& s=b.scope;
      const auto n=orders(p);
      stops_.try_emplace(s.account_id,0);
      if (!b.valid() || !route.query_rows || b.scope!=p.scope || b.reference!=p.reference ||
          !currencies.contains(s.account_id) || currencies.at(s.account_id)!=b.reference.currency ||
          !capabilities(b.vendor).supports(route.offset) || !p.strategy.lots || !n ||
          n>SIZE_MAX/p.strategy.lots || !streams.insert({s.producer_id,s.partition_key,s.epoch}).second ||
          (p.correction_capacity && !streams.insert({p.correction_producer,s.partition_key,p.correction_epoch}).second))
        return false;
      const auto [account,fresh]=accounts.emplace(
        std::tuple{b.vendor,b.broker.view(),b.cash_account.view()},s.account_id);
      if (!fresh && account->second!=s.account_id) return false;
      if (!route.fill_budget) route.fill_budget=n*p.strategy.lots;
      const auto fills=route.fill_budget;
      if (fills<p.strategy.lots || p.correction_capacity>(SIZE_MAX-fills)/n/2 ||
          n>(SIZE_MAX-fills-n*p.correction_capacity)/8) return false;
      auto [g,added]=groups.emplace(Key{s.account_id,s.venue_id,s.instrument_id},inventory_.size());
      if (added) inventory_.emplace_back();
      book_.push_back(g->second);
      inventory_[g->second].lanes.push_back(i);
    }
    for (auto& inv:inventory_) {
      const auto& base=routes_[inv.lanes.front()];
      std::vector<Scope> others;
      U total=0,events=0;
      for (const auto i:inv.lanes) {
        const auto& p=c.partitions[i];
        const auto n=orders(p),m=routes_[i].fill_budget+2*n*p.correction_capacity;
        if (routes_[i].initial!=base.initial || n>SIZE_MAX/retained_-total ||
            m>SIZE_MAX/retained_-events) return false;
        total+=n;
        events+=m;
        if (i!=inv.lanes.front()) others.push_back(p.scope);
      }
      inv.risk=std::make_shared<Risk>(base.binding,base.initial,total*retained_,events*retained_,others);
      for (const auto i:inv.lanes)
        if (inv.risk->frozen() || !inv.risk->matches(routes_[i].binding)) return false;
    }
    return true;
  }
public:
  static std::unique_ptr<CounterRoutesV1> start(Config c,Owner::Permit permit,
      Owner::Limits limits,std::span<const Funding> funds,const std::filesystem::path& path,
      std::span<const Route> routes,std::size_t retained=0,
      std::shared_ptr<ICounterEvidenceV1> evidence={}) try {
    if (runtime::HotPathIoScopeV1::active() || routes.empty() || routes.size()!=c.partitions.size() ||
        !limits.segments || retained>limits.segments || permit.scope!=c.group) return {};
    auto r=std::unique_ptr<CounterRoutesV1>(new CounterRoutesV1);
    r->retained_=retained ? retained : limits.segments;
    r->routes_.assign(routes.begin(),routes.end());
    if (!r->initialize(c,funds) || routes.size()>SIZE_MAX/r->retained_) return {};
    r->numbers_=std::make_unique<CounterNativeNumbersV1>(routes.size()*r->retained_);
    r->segments_.reserve(r->retained_);
    r->segments_.push_back(std::make_unique<Segment>(c));
    if (!r->sessions(*r->segments_.front())) return {};
    r->segments_.front()->gate.active=r->segments_.front()->gate.bound=true;
    r->owner_=Owner::start(std::move(c),permit,limits,funds,path);
    if (!r->owner_) return {};
    if (evidence) {
      for (const auto& f:funds) r->terms_.emplace(f.account,f);
      r->capture_=std::make_shared<CounterCaptureV1>(std::move(evidence),permit.day);
      r->bind(permit.valid_from_ns);
      if (r->capture_->lost()) return {};
    }
    return r;
  } catch (...) { return {}; }

  bool evidence_lost() const { return capture_ && capture_->lost(); }
  const Owner& owner() const { return *owner_; }
  void warm_next(std::size_t index) noexcept {
    if (std::this_thread::get_id()!=owner_thread_ || index>=routes_.size()) return;
    owner_->warm_next(index);
    const auto& adapter=segments_[active_]->adapters[index];
    if (adapter) adapter->warm_next();
  }
  template<class Protocol>
  ContinuousCounterV1<Protocol>* attach(std::size_t index,U generation=0) {
    if (index>=routes_.size() || routes_[index].binding.vendor!=Protocol::vendor ||
        runtime::HotPathIoScopeV1::active()) return nullptr;
    auto* s=segments_[active_].get();
    if (generation && generation!=s->config.group.generation) {
      s=segments_.back().get();
      if (generation!=s->config.group.generation) return nullptr;
    }
    auto& slot=s->adapters[index];
    if (slot) return nullptr;
    auto r=routes_[index];
    const auto& p=s->config.partitions[index];
    r.binding.scope=p.scope;
    auto adapter=std::unique_ptr<ContinuousCounterV1<Protocol>>(new ContinuousCounterV1<Protocol>(
      owner_,std::move(r.binding),s->config.group.generation,orders(p),r.query_rows,
      r.fill_budget,p.strategy.lots,p.strategy.side,r.offset,inventory_[book_[index]].risk,
      orders(p)*p.correction_capacity));
    adapter->segment_gate_=&s->gate;
    adapter->index_=index;
    adapter->capture_=capture_;
    adapter->account_stop_=&stops_.at(p.scope.account_id);
    adapter->shared_ids_=s->ids[index].get();
    adapter->numbers_=numbers_.get();
    auto* result=adapter.get();
    slot=std::move(adapter);
    return result;
  }

  // The owner checks exact successor, renewed authority and clock barrier.
  // No route may claim a second initial position. Build indexes before arming.
  bool arm(const Config& c,Owner::Permit permit,const std::filesystem::path& path) {
    if (runtime::HotPathIoScopeV1::active() || segments_.size()!=active_+1 ||
        segments_.size()>=retained_ || c.partitions.size()!=routes_.size()) return false;
    auto s=std::make_unique<Segment>(c);
    for (const auto& inv:inventory_) {
      if (inv.risk->frozen()) return false;
      Renewal next{{},runtime::FixedIndexV1<3>(inv.lanes.size())};
      for (auto i:inv.lanes) {
        const auto& scope=c.partitions[i].scope;
        if (!next.index.insert(Risk::strategy_key(scope),next.scopes.size())) return false;
        next.scopes.push_back(scope);
      }
      s->prepared.push_back(std::move(next));
    }
    if (!sessions(*s)) return false;
    auto prepared=Owner::prepare(c,permit,path);
    if (!prepared || !owner_->arm(*prepared)) return false;
    segments_[active_]->gate.until=permit.valid_from_ns;
    segments_.push_back(std::move(s));
    return true;
  }

  bool advance(U now) {
    if (segments_.size()!=active_+2 || !owner_->advance(now)) return false;
    segments_[active_]->gate.active=false;
    auto& s=*segments_[++active_];
    for (std::size_t i=0;i<inventory_.size();++i) {
      auto& risk=*inventory_[i].risk;
      auto& next=s.prepared[i];
      if (next.scopes.front().trading_day!=risk.binding_.scope.trading_day)
        for (auto& b:risk.book_) {
          b.yesterday+=b.today;
          b.frozen_yesterday+=b.frozen_today;
          b.today=b.frozen_today=0;
        }
      risk.binding_.scope=next.scopes.front();
      risk.strategies_.swap(next.scopes);
      swap(risk.strategy_index_,next.index);
    }
    s.gate.active=s.gate.bound=true;
    bind(now);
    return true;
  }
};
}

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
    CounterHistoryBudgetV1 history{};
    std::shared_ptr<const TapTraderModeV1> trader{};
  };
private:
  struct Inventory {
    std::vector<std::size_t> lanes;
    std::shared_ptr<Risk::Ledger> ledger;
  };
  struct Segment {
    Config config;
    CounterSegmentV1 gate;
    std::vector<std::unique_ptr<CounterRouteEndpointV1>> adapters;
    std::shared_ptr<const int> leases=std::make_shared<const int>(0);
    std::vector<std::unique_ptr<CounterRouteEndpointV1>> staged;
    bool pinned{};
    std::vector<Offset> offsets;
    std::map<std::tuple<U,Text,Text>,char> tap_modes;
    std::vector<std::shared_ptr<Risk>> risks;
    std::vector<std::shared_ptr<CounterSessionIdsV1>> ids;
    explicit Segment(Config c):config(std::move(c)),adapters(config.partitions.size()) {
      staged.resize(adapters.size());
      gate.issued.reserve(adapters.size());
    }
  };
  std::shared_ptr<Owner> owner_;
  const std::thread::id owner_thread_{std::this_thread::get_id()};
  std::unique_ptr<CounterNativeNumbersV1> numbers_;
  std::shared_ptr<CounterCaptureV1> capture_;
  std::map<U,Funding> terms_;
  // The owner is the only producer. Only the writer can change the free
  // space between this check and Bind, and it can only add space.
  bool can_bind() const {
    return !capture_ || (routes_.size()==1 ? capture_->can_admit() :
                         capture_->can_checkpoint(routes_.size()));
  }
  bool bind(U now) {
    if (!capture_) return true;
    const auto& c=segments_[active_]->config;
    capture_->day=c.partitions.front().scope.trading_day;
    for (std::size_t i=0;i<routes_.size();++i) {
      const auto& s=c.partitions[i].scope;
      capture_->bind(*owner_,*segments_[active_]->risks[book_[i]],terms_.at(s.account_id),
          routes_[i].initial,i,c.group.generation,routes_[i].binding.vendor,c.partitions[i],now);
      if (capture_->lost()) return false;
    }
    return true;
  }
  std::vector<Route> routes_;
  std::vector<std::unique_ptr<Segment>> segments_;
  std::vector<Inventory> inventory_;
  std::vector<std::size_t> book_;
  std::size_t active_{},retained_{};
  U retired_through_{};
  std::map<U,unsigned char> stops_;
  CounterRoutesV1()=default;
  bool sessions(Segment& s) const {
    std::map<std::tuple<Vendor,U,U>,std::vector<std::size_t>> keys;
    s.ids.resize(routes_.size());
    for (std::size_t i=0;i<routes_.size();++i) {
      const auto& b=routes_[i].binding;
      const auto& scope=s.config.partitions[i].scope;
      keys[{b.vendor,scope.account_id,scope.venue_session_id}].push_back(i);
    }
    const auto capacity=runtime::FixedIndexV1<11>::max_capacity();
    for (const auto& entry:keys) {
      std::size_t total=0,refs=0;
      CounterHistoryBudgetV1 budget{};
      for (auto i:entry.second) {
        const auto& p=s.config.partitions[i];
        const auto n=orders(p);
        const auto& r=routes_[i];
        if (!n || p.correction_capacity>(SIZE_MAX-r.fill_budget)/n) return false;
        const auto fills=r.fill_budget+n*p.correction_capacity;
        const auto h=r.history.resolve(r.binding.vendor,n,fills);
        if (!h || h->amendments>capacity/3-budget.amendments ||
            h->fix_statuses>capacity-budget.fix_statuses || fills+2*n>capacity-total) return false;
        refs+=n;
        budget.amendments+=h->amendments;
        budget.fix_statuses+=h->fix_statuses;
        total+=fills+2*n;
      }
      if (entry.second.size()==1) continue;
      const bool fix=std::get<0>(entry.first)==Vendor::Fix;
      auto ids=std::make_shared<CounterSessionIdsV1>(total,fix,budget,refs);
      for (auto i:entry.second) s.ids[i]=ids;
    }
    return true;
  }
  static U orders(const BusinessPartitionV1& p) {
    return p.order_capacity ? p.order_capacity : p.strategy.max_sequence;
  }
  // Match the owner's cold quote budget. Divide the remaining prefix
  // among inventory books, counting shared strategies only once.
  static std::size_t warm_orders(U& remaining,std::size_t books,U count) {
    const auto n=std::min(count,remaining/books);
    remaining-=n;
    return n;
  }
  bool initialize(const Config& c,std::span<const Funding> funds) {
    using Key=std::array<U,3>;
    std::set<Key> streams;
    std::map<Key,std::size_t> groups;
    std::map<std::tuple<Vendor,Text,Text>,U> accounts;
    std::map<std::array<Text,4>,Key> tap_contracts;
    std::map<std::pair<U,Text>,const TapTraderModeV1*> traders;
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
      if (!b.valid() || !route.query_rows || route.query_rows>std::vector<Row>{}.max_size() ||
          b.scope!=p.scope || b.reference!=p.reference ||
          !currencies.contains(s.account_id) || currencies.at(s.account_id)!=b.reference.currency ||
          !capabilities(b.vendor).supports(route.offset) || !p.strategy.lots || !n ||
          !Risk::compatible(route.initial.close_rule,route.offset) ||
          n>SIZE_MAX/p.strategy.lots || !streams.insert({s.producer_id,s.partition_key,s.epoch}).second ||
          (p.correction_capacity && !streams.insert({p.correction_producer,s.partition_key,p.correction_epoch}).second))
        return false;
      const auto [account,fresh]=accounts.emplace(
        std::tuple{b.vendor,b.broker.view(),b.cash_account.view()},s.account_id);
      if (!fresh && account->second!=s.account_id) return false;
      if (route.trader) {
        if (!route.trader->matches(b)) return false;
        const auto [it,first]=traders.emplace(std::pair{s.tenant_id,route.trader->id().view()},route.trader.get());
        if (!first && it->second!=route.trader.get()) return false;
      }
      if (b.vendor==Vendor::Tap) {
        const std::array<Text,4> native{b.cash_account.view(),b.exchange.view(),
                                        b.product.view(),b.contract.view()};
        const Key internal{s.account_id,s.venue_id,s.instrument_id};
        const auto [it,first]=tap_contracts.emplace(native,internal);
        if (!first && it->second!=internal) return false;
      }
      if (!route.fill_budget) route.fill_budget=n*p.strategy.lots;
      const auto fills=route.fill_budget;
      if (fills<p.strategy.lots || p.correction_capacity>(SIZE_MAX-fills)/n/2 ||
          n>(SIZE_MAX-fills-n*p.correction_capacity)/8) return false;
      auto [g,added]=groups.emplace(Key{s.account_id,s.venue_id,s.instrument_id},inventory_.size());
      if (added) inventory_.emplace_back();
      book_.push_back(g->second);
      inventory_[g->second].lanes.push_back(i);
    }
    U warm=c.prefault_rows/3;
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
      const auto books=inventory_.size()-segments_.front()->risks.size();
      auto risk=std::make_shared<Risk>(base.binding,base.initial,total,events,others,
                                       warm_orders(warm,books,total));
      inv.ledger=risk->ledger_;
      segments_.front()->risks.push_back(risk);
      for (const auto i:inv.lanes)
        if (risk->frozen() || !risk->matches(routes_[i].binding)) return false;
    }
    return true;
  }
public:
  // Optional offline storage hooks are used only by the segment writer.
  // Their context must outlive the owner and any retained source leases.
  static std::unique_ptr<CounterRoutesV1> start(Config c,Owner::Permit permit,
      Owner::Limits limits,std::span<const Funding> funds,const std::filesystem::path& path,
      std::span<const Route> routes,std::size_t retained=0,
      std::shared_ptr<ICounterEvidenceV1> evidence={},runtime::JournalCommitIoV1 io={}) try {
    if (runtime::HotPathIoScopeV1::active() || routes.empty() || routes.size()!=c.partitions.size() ||
        !limits.segments || retained>limits.segments || permit.scope!=c.group) return {};
    auto r=std::unique_ptr<CounterRoutesV1>(new CounterRoutesV1);
    r->retained_=retained ? retained : limits.segments;
    r->routes_.assign(routes.begin(),routes.end());
    r->segments_.push_back(std::make_unique<Segment>(c));
    if (!r->initialize(c,funds) || routes.size()>SIZE_MAX/r->retained_) return {};
    r->numbers_=std::make_unique<CounterNativeNumbersV1>(routes.size()*r->retained_);
    r->segments_.reserve(r->retained_);
    if (!r->sessions(*r->segments_.front())) return {};
    if (evidence) {
      for (const auto& f:funds) r->terms_.emplace(f.account,f);
      r->capture_=std::make_shared<CounterCaptureV1>(std::move(evidence),permit.day);
      if (!r->can_bind()) return {};
    }
    r->owner_=Owner::start(std::move(c),permit,limits,funds,path,io);
    if (!r->owner_ || !r->bind(permit.valid_from_ns)) return {};
    r->segments_.front()->gate.active=r->segments_.front()->gate.bound=true;
    return r;
  } catch (...) { return {}; }

  bool evidence_lost() const { return capture_ && capture_->lost(); }
  const Owner& owner() const { return *owner_; }
  void warm_next(std::size_t index) noexcept {
    if (std::this_thread::get_id()!=owner_thread_ || index>=routes_.size()) return;
    if (capture_) capture_->warm_next();
    owner_->warm_next(index);
    const auto& adapter=segments_[active_]->adapters[index];
    if (adapter) adapter->warm_next();
  }
  template<class Protocol>
  ContinuousCounterV1<Protocol>* attach(std::size_t index,U generation=0) {
    return install<Protocol>(index,generation,nullptr);
  }
  // Owner only. A Lease must outlive all local aliases and expire before
  // controller destruction. Retirement cannot invalidate a leased adapter.
  class Lease {
    friend class CounterRoutesV1;
    std::shared_ptr<const int> pin_;
  };
  template<class Protocol>
  ContinuousCounterV1<Protocol>* borrow(Lease& lease,std::size_t index,U generation=0) {
    return lease.pin_ ? nullptr : install<Protocol>(index,generation,&lease);
  }
private:
  template<class Protocol>
  std::unique_ptr<ContinuousCounterV1<Protocol>> build(Segment* s,std::size_t index) const {
    auto r=routes_[index];
    const auto& p=s->config.partitions[index];
    r.binding.scope=p.scope;
    if (!s->offsets.empty()) r.offset=s->offsets[index];
    auto adapter=std::unique_ptr<ContinuousCounterV1<Protocol>>(new ContinuousCounterV1<Protocol>(
      owner_,std::move(r.binding),s->config.group.generation,orders(p),r.query_rows,
      r.fill_budget,p.strategy.lots,p.strategy.side,r.offset,s->risks[book_[index]],
      orders(p)*p.correction_capacity,r.history,r.trader));
    if constexpr (Protocol::vendor==Vendor::Tap) {
      const auto& b=routes_[index].binding;
      adapter->product_mode_=&s->tap_modes[{b.scope.account_id,b.exchange.view(),b.product.view()}];
    }
    return adapter;
  }
  template<class Protocol>
  ContinuousCounterV1<Protocol>* install(std::size_t index,U generation,Lease* lease) {
    if (std::this_thread::get_id()!=owner_thread_ || index>=routes_.size() || routes_[index].binding.vendor!=Protocol::vendor ||
        runtime::HotPathIoScopeV1::active()) return nullptr;
    auto* s=segments_[active_].get();
    if (generation && generation!=s->config.group.generation) {
      s=segments_.back().get();
      if (generation!=s->config.group.generation) return nullptr;
    }
    auto& slot=s->adapters[index];
    if (slot) return nullptr;
    const auto& p=s->config.partitions[index];
    auto& spare=s->staged[index];
    auto* adapter=spare ? dynamic_cast<ContinuousCounterV1<Protocol>*>(spare.get()) : nullptr;
    if (spare && !adapter) return nullptr;
    if (!adapter) {
      try { spare=build<Protocol>(s,index); }
      catch (const std::bad_alloc&) { return nullptr; }
      catch (const std::length_error&) { return nullptr; }
      adapter=static_cast<ContinuousCounterV1<Protocol>*>(spare.get());
    }
    adapter->segment_gate_=&s->gate;
    adapter->index_=index;
    adapter->capture_=capture_;
    adapter->account_stop_=&stops_.at(p.scope.account_id);
    adapter->shared_ids_=s->ids[index].get();
    adapter->numbers_=numbers_.get();
    if (lease) lease->pin_=s->leases;
    else s->pinned=true;
    slot=std::move(spare);
    return adapter;
  }

public:
  class Retirement final {
  public:
    // The last two states have consumed the ticket. Neither can be retried.
    enum class Status { Pending,Deferred,Published,EvidenceLost };
    [[nodiscard]] Status status() const noexcept { return status_; }
    [[nodiscard]] std::size_t checkpoint_rows() const noexcept { return checkpoint_.size(); }
  private:
    friend class CounterRoutesV1;
    Status status_{Status::Pending};
    std::unique_ptr<Owner::Retirement> ticket_;
    std::vector<std::unique_ptr<Segment>> retired_;
    U first_{};
    // Prepared from confirmed receipt keys and market marks only. These
    // records describe one atomic replacement, never a new send permit.
    std::vector<CounterEventV1> checkpoint_;
  public:
    // Cold worker. Destroy the ticket on that worker after publication.
    bool prepare(const MemorySettlementDeliveryV1& receipt,
                 std::span<const RollingAccountsV1::Mark> marks) {
      const auto* item=&receipt;
      return prepare({&item,1},marks);
    }
    bool prepare(std::span<const MemorySettlementDeliveryV1* const> items,
                 std::span<const RollingAccountsV1::Mark> marks) {
      if (!ticket_ || items.size()!=retired_.size() ||
          !Owner::prepare_retirement(*ticket_,items,marks)) return false;
      if (checkpoint_.empty()) return true;
      for (std::size_t i=0;i<items.size();++i) {
        auto& row=checkpoint_[i];
        const auto& key=items[i]->key();
        row.request=key.consumer;
        row.published=key.ordinal;
        row.revision=key.scope.revision;
      }
      for (std::size_t i=items.size();i<checkpoint_.size();++i) {
        auto& row=checkpoint_[i];
        const auto mark=std::ranges::find_if(marks,[&](const auto& m){
          return m.instrument.venue_id==row.scope.venue_id &&
                 m.instrument.instrument_id==row.scope.instrument_id;
        });
        if (mark==marks.end()) return false;
        row.ticks=mark->price_ticks;
        row.request=items.front()->key().consumer;
      }
      return true;
    }
  };
  std::size_t retained() const { return segments_.size(); }
  std::unique_ptr<Retirement> capture_retirement(U generation) const {
    if (std::this_thread::get_id()!=owner_thread_ || runtime::HotPathIoScopeV1::active() ||
        evidence_lost() || !active_) return {};
    // If a late fill follows a successor fill the owner requires one
    // contiguous prefix and merges its fills by global execution order.
    for (std::size_t i=0;i<active_;++i) {
      if (segments_[i]->pinned) return {};
      if (segments_[i]->config.group.generation!=generation) continue;
      auto r=std::make_unique<Retirement>();
      r->first_=segments_.front()->config.group.generation;
      r->retired_.resize(i+1);
      if (capture_) {
        const auto count=i+1;
        if (routes_.size()>SIZE_MAX-count) return {};
        r->checkpoint_.resize(count+routes_.size());
        U preceding=retired_through_;
        for (U j=0;j<count;++j) {
          const auto& c=segments_[j]->config;
          auto& row=r->checkpoint_[j];
          row.action=CounterActionV1::Receipt;
          row.scope=c.partitions.front().scope;
          row.vendor=routes_.front().binding.vendor;
          row.segment=c.group.generation;
          row.predecessor=preceding;
          row.target=generation;
          row.sequence=count;
          preceding=row.segment;
        }
        for (U j=0;j<routes_.size();++j) {
          const auto& b=routes_[j].binding;
          auto& row=r->checkpoint_[count+j];
          row.action=CounterActionV1::Retire;
          row.scope=b.scope;
          row.vendor=b.vendor;
          row.route=j;
          row.sequence=routes_.size();
          row.target=generation;
          counter_units_v1(row,b.reference);
        }
      }
      // At most one counter per account/instrument and retained segment.
      // Do not scan historical orders or trust a segment-level "done" flag.
      std::vector<Owner::TerminalHold> confirmed;
      for (std::size_t j=0;j<=i;++j) {
        const auto& segment=*segments_[j];
        for (const auto& risk:segment.risks)
          if (risk->terminal_lots_)
            confirmed.push_back({segment.config.group.generation,
                                 risk->binding_.scope.account_id,risk->terminal_lots_});
      }
      r->ticket_=owner_->capture_terminal(generation,confirmed);
      if (!r->ticket_) return {};
      return r;
    }
    return {};
  }
  // False may also mean the owner committed but the evidence did not.
  // Inspect the ticket before considering a retry.
  bool publish_retirement(Retirement& r) {
    using Status=Retirement::Status;
    const auto count=r.retired_.size();
    if (std::this_thread::get_id()!=owner_thread_ || runtime::HotPathIoScopeV1::active() ||
        !count || !r.ticket_ || r.retired_.front()) return false;
    // A different ticket may have retired this prefix since the last check.
    r.status_=Status::Pending;
    if (count>active_ || segments_.front()->config.group.generation!=r.first_ ||
        std::ranges::any_of(stops_,[](const auto& x){return x.second!=0;}) ||
        std::ranges::any_of(inventory_,[](const auto& i){return i.ledger->frozen;})) return false;
    for (std::size_t i=0;i<count;++i) {
      const auto& s=*segments_[i];
      if (s.pinned || s.leases.use_count()!=1 ||
          std::ranges::any_of(s.adapters,[](const auto& adapter){
            return adapter && !adapter->settled_route();
          })) return false;
    }
    // Preflight the whole in-memory group. No other producer can consume
    // these slots. A full queue leaves the prepared ticket retryable.
    if (capture_) {
      if (r.checkpoint_.size()<count || r.checkpoint_.size()-count!=routes_.size()) return false;
      for (U i=0;i<count;++i) {
        const auto& row=r.checkpoint_[i];
        if (!row.request || !row.published ||
            row.published!=owner_->published(row.segment)) return false;
      }
      if (!capture_->can_checkpoint(r.checkpoint_.size())) {
        if (capture_->writable()) r.status_=Status::Deferred;
        return false;
      }
    }
    if (!owner_->publish_checked_retirement(*r.ticket_,bool(capture_))) return false;
    // The owner has already moved this prefix. Finish the same transition
    // even if the writer fails, but never send a suffix after a missing row.
    if (capture_) {
      const auto& c=segments_[active_]->config;
      for (auto& row:r.checkpoint_) {
        if (capture_->lost()) break;
        row.day=capture_->day;
        if (row.action==CounterActionV1::Receipt) {
          capture_->stage(row);
          continue;
        }
        row.scope=c.partitions[row.route].scope;
        row.segment=c.group.generation;
        row.published=owner_->published(row.segment);
        const auto available=owner_->settled().accounts().at(row.scope.account_id).available;
        row.opening=available>0 ? U(available) : 0;
        if (row.route+1==routes_.size())
          capture_->append(*owner_,*segments_[active_]->risks[book_[row.route]],row,0);
        else capture_->stage(row);
      }
    }
    for (std::size_t i=0;i<count;++i) {
      for (const auto& risk:segments_[i]->risks)
        risk->ledger_->unsettled-=risk->unsettled_;
      segments_[i]->gate.bound=false;
      r.retired_[i]=std::move(segments_[i]);
    }
    segments_.erase(segments_.begin(),segments_.begin()+count);
    active_-=count;
    if (evidence_lost()) {
      r.status_=Status::EvidenceLost;
      return false;
    }
    if (capture_) retired_through_=r.checkpoint_.back().target;
    r.status_=Status::Published;
    return true;
  }
  class Prepared final {
    friend class CounterRoutesV1;
    std::unique_ptr<Owner::Prepared> owner;
    std::unique_ptr<Segment> segment;
    std::weak_ptr<Owner> origin;
    U from{};
  };
  // Cold preparation uses immutable route specifications only. The owner
  // remains the sole authority for successor identity and activation.
  std::unique_ptr<Prepared> prepare(const Config& c,Owner::Permit permit,
                                   const std::filesystem::path& path,
                                   std::span<const Offset> offsets={},
                                   runtime::JournalCommitIoV1 io={}) const {
    if (runtime::HotPathIoScopeV1::active() || c.partitions.size()!=routes_.size()) return {};
    auto out=std::make_unique<Prepared>();
    out->origin=owner_;
    out->from=permit.valid_from_ns;
    auto s=std::make_unique<Segment>(c);
    if (!offsets.empty()) {
      if (offsets.size()!=routes_.size()) return {};
      for (std::size_t i=0;i<offsets.size();++i) {
        const auto prior=routes_[i].offset;
        if (prior==offsets[i]) continue;
        // Renew only the date bucket of an already approved explicit close.
        if (!((prior==Offset::CloseToday && offsets[i]==Offset::CloseYesterday) ||
              (prior==Offset::CloseYesterday && offsets[i]==Offset::CloseToday)) ||
            !capabilities(routes_[i].binding.vendor).supports(offsets[i])) return {};
      }
      s->offsets.assign(offsets.begin(),offsets.end());
    }
    out->owner=Owner::prepare(c,permit,path,io);
    if (!out->owner) return {};
    U warm=c.prefault_rows/3;
    for (const auto& inv:inventory_) {
      const auto k=inv.lanes.front();
      auto binding=routes_[k].binding;
      binding.scope=c.partitions[k].scope;
      std::vector<Scope> others;
      U total=0,events=0;
      for (auto i:inv.lanes) {
        const auto& p=c.partitions[i];
        const auto n=orders(p);
        if (!n || p.correction_capacity>(SIZE_MAX-routes_[i].fill_budget)/n/2 ||
            n>SIZE_MAX-total || routes_[i].fill_budget+2*n*p.correction_capacity>SIZE_MAX-events)
          return {};
        total+=n;
        events+=routes_[i].fill_budget+2*n*p.correction_capacity;
        if (i!=k) others.push_back(p.scope);
      }
      const auto books=inventory_.size()-s->risks.size();
      auto risk=std::make_shared<Risk>(binding,routes_[k].initial,total,events,others,
                                       warm_orders(warm,books,total));
      if (risk->frozen()) return {};
      s->risks.push_back(std::move(risk));
    }
    if (!sessions(*s)) return {};
    out->segment=std::move(s);
    return out;
  }
  // Empty, disconnected protocol buffers only. A later owner login and
  // explicit permit are mandatory even when amendment storage was reserved.
  template<class Protocol>
  bool stage(Prepared& next,std::size_t index,bool amendments=false) const try {
    if (runtime::HotPathIoScopeV1::active() || next.origin.lock()!=owner_ || !next.segment ||
        index>=routes_.size() || next.segment->staged[index] ||
        routes_[index].binding.vendor!=Protocol::vendor) return false;
    const auto n=orders(next.segment->config.partitions[index]);
    auto adapter=build<Protocol>(next.segment.get(),index);
    if (amendments) adapter->prepare_amendments(n);
    next.segment->staged[index]=std::move(adapter);
    return true;
  } catch (const std::bad_alloc&) { return false; }
  bool arm(Prepared& next) {
    if (std::this_thread::get_id()!=owner_thread_ || runtime::HotPathIoScopeV1::active() ||
        next.origin.lock()!=owner_ || !next.segment || segments_.size()!=active_+1 ||
        segments_.size()>=retained_ ||
        std::ranges::any_of(inventory_,[](const auto& i){return i.ledger->frozen;}) ||
        !owner_->arm(*next.owner)) return false;
    for (std::size_t i=0;i<inventory_.size();++i)
      next.segment->risks[i]->ledger_=inventory_[i].ledger;
    segments_[active_]->gate.until=next.from;
    segments_.push_back(std::move(next.segment));
    return true;
  }
  bool arm(const Config& c,Owner::Permit permit,const std::filesystem::path& path) {
    if (std::this_thread::get_id()!=owner_thread_ || segments_.size()!=active_+1 ||
        segments_.size()>=retained_) return false;
    auto next=prepare(c,permit,path);
    return next && arm(*next);
  }

  bool advance(U now) {
    if (std::this_thread::get_id()!=owner_thread_ || segments_.size()!=active_+2) return false;
    if (!can_bind()) {
      // Keep the armed successor retryable without admitting stale old-day work.
      owner_->tick(now);
      return false;
    }
    if (!owner_->advance(now)) return false;
    segments_[active_]->gate.active=false;
    auto& s=*segments_[++active_];
    for (auto& inv:inventory_) {
      auto& ledger=*inv.ledger;
      const U day=s.config.partitions[inv.lanes.front()].scope.trading_day;
      if (day!=ledger.day) ledger.advance(day);
    }
    // Owner and positions have crossed the barrier. On writer failure keep
    // the successor closed, never retry the batch or restore old send rights.
    if (!bind(now)) return false;
    s.gate.active=s.gate.bound=true;
    return true;
  }
};
}

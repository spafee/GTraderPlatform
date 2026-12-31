#include "memory_business_internal.hpp"
#include <gtrader/gateway_sim/simulated_fill_v1.hpp>
#include <set>
#include <map>
#include <unistd.h>
#include <pthread.h>

namespace gtrader::execution_projection {
using namespace business;
using namespace trading_sim;
using Group=MemoryBusinessGroupV1;
using Step=BusinessStepV1;
using Kind=MemoryRouteKindV1;
using Side=contracts::Side;

bool BusinessGroupConfigV1::operator==(const BusinessGroupConfigV1& o) const {
  return amendment_capacity==o.amendment_capacity && active_slots==o.active_slots && generation_orders==o.generation_orders &&
      group==o.group && partitions==o.partitions && policy.version==o.policy.version &&
      std::ranges::equal(policy.permitted_pairs,o.policy.permitted_pairs,[](const auto& a,const auto& b){
        return a.tenant_id==b.tenant_id && a.account_a==b.account_a && a.account_b==b.account_b &&
               a.venue_id==b.venue_id && a.instrument_id==b.instrument_id;
      }) && price.venue_id==o.price.venue_id && price.instrument_id==o.price.instrument_id &&
      price.price_ticks==o.price.price_ticks && price.snapshot_id==o.price.snapshot_id &&
      price.approved_policy_version==o.price.approved_policy_version &&
      internal_producer==o.internal_producer && internal_epoch==o.internal_epoch &&
      internal_session==o.internal_session;
}

// Additional local exclusion for issuers sharing one process. File or
// receiver fencing and an independent opening cut remain mandatory across
// processes. The authority never derives from an archive or a generation.
struct Group::Claims {
  using Key=std::pair<Word,Word>;
  std::mutex mutex;
  struct Entry {
    const Reservation* owner;
    bool held;
  };
  std::map<Key,Entry> accounts;
  inline static std::atomic<Claims*> current{};
  static_assert(std::atomic<Claims*>::is_always_lock_free);

  static Claims* instance() {
    static const bool ready=::pthread_atfork(nullptr,nullptr,[] {
      // Do not acquire a mutex copied from another process. Its owner
      // thread may no longer exist. Inherited groups and cuts are stale.
      current.store(nullptr,std::memory_order_relaxed);
    })==0;
    if (!ready) return nullptr;
    if (auto* p=current.load()) return p;
    auto fresh=std::make_unique<Claims>();
    Claims* expected=nullptr;
    // Process lifetime, including destruction of static group handles.
    if (current.compare_exchange_strong(expected,fresh.get())) return fresh.release();
    return expected;
  }
};

// A stopped issuer may still request its checkpoint after joining the
// writer. A later claimant permanently supersedes that permission, even
// after it stops. Only live owners or pending transfers retain entries.
struct Group::Reservation {
  Claims* registry;
  std::set<Claims::Key> keys;
  explicit Reservation(Claims* owner):registry(owner) {}
  ~Reservation() {
    if (registry!=Claims::current.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(registry->mutex);
    for (auto key:keys) {
      const auto found=registry->accounts.find(key);
      if (found!=registry->accounts.end() && found->second.owner==this)
        registry->accounts.erase(found);
    }
  }
};

Group::MemoryBusinessGroupV1(BusinessGroupConfigV1 c)
    :history_(std::make_shared<History>(std::move(c))),claims_(Claims::instance()) {}
Group::~MemoryBusinessGroupV1() { release_accounts(); }

bool Group::in_process() const noexcept {
  return claims_ && claims_==Claims::current.load(std::memory_order_relaxed);
}

bool Group::on_owner() const noexcept {
  return in_process() && owner_==std::this_thread::get_id();
}

bool Group::claim_accounts() {
  if (!on_owner() || reservation_) return false;
  auto grant=std::make_shared<Reservation>(claims_);
  for (const auto& p:history_->config.partitions)
    grant->keys.emplace(p.scope.tenant_id,p.scope.account_id);
  std::map<Claims::Key,Claims::Entry> pending;
  for (auto key:grant->keys) pending.emplace(key,Claims::Entry{grant.get(),true});
  std::lock_guard lock(claims_->mutex);
  for (auto key:grant->keys) {
    const auto prior=claims_->accounts.find(key);
    if (prior!=claims_->accounts.end() && prior->second.held) return false;
  }
  // No allocation or partial replacement after checking the entire set.
  claims_->accounts.merge(pending);
  for (auto [key,value]:pending) claims_->accounts.at(key)=value;
  reservation_=std::move(grant);
  return true;
}

bool Group::reserve_handoff() {
  if (!on_owner() || !reservation_) return false;
  std::lock_guard lock(claims_->mutex);
  for (auto key:reservation_->keys) {
    const auto prior=claims_->accounts.find(key);
    if (prior==claims_->accounts.end() || prior->second.owner!=reservation_.get()) return false;
  }
  for (auto key:reservation_->keys) claims_->accounts.at(key).held=true;
  return true;
}

void Group::release_accounts() noexcept {
  if (!reservation_ || claims_!=Claims::current.load(std::memory_order_relaxed)) return;
  std::lock_guard lock(claims_->mutex);
  for (auto key:reservation_->keys) {
    const auto found=claims_->accounts.find(key);
    if (found!=claims_->accounts.end() && found->second.owner==reservation_.get())
      found->second.held=false;
  }
}

// Checked product-and-sum before any size-dependent allocation. Include
// retained evidence, AVL nodes, OMS executions, receipts and active state.
bool Budget::compute(const BusinessGroupConfigV1& c) {
  const auto add=[](U& total,U n,U width) {
    if (n && width>(U(PTRDIFF_MAX)-total)/n) return false;
    total+=n*width;
    return true;
  };
  if (!c.active_slots || c.partitions.empty() || !c.group.valid()) return false;
  U quantity=0;
  for (const auto& p:c.partitions) {
    const auto& q=p.strategy;
    const U n=p.order_capacity ? p.order_capacity : q.max_sequence;
    if (!n || n>q.max_sequence || !q.lots || !p.correction_capacity ||
        p.correction_capacity==UINT64_MAX || !add(slots,n,1) ||
        !add(quotes,q.max_sequence,1) || !add(quantity,n,q.lots) ||
        !add(corrections,n,p.correction_capacity) ||
        !add(fills,n*q.lots,1+p.correction_capacity)) return false;
  }
  // Reports include acceptance and cancellation. Pair, submit, cancel
  // request and withdrawal require at most three further rows per order.
  if (!add(reports,fills,1) || !add(reports,slots,2) ||
      !add(events,quotes,1) || !add(events,reports,1) || !add(events,corrections,1) ||
      !add(events,slots,3) || !add(events,c.partitions.size(),1) || !add(events,1,1) ||
      !add(events,c.amendment_capacity,2) ||
      (c.amendment_capacity && (!add(bytes,slots,2*sizeof(BusinessAmendmentV1)) ||
          !add(bytes,fills,sizeof(std::int64_t)) || !add(bytes,c.amendment_capacity,128))) ||
      !add(bytes,c.active_slots,192) || !add(bytes,events,sizeof(Row)) ||
      !add(bytes,(events-1)/HistoryRows::block_size+1,HistoryRows::metadata) ||
      !add(bytes,std::min<U>(events,HistoryRows::block_size),sizeof(Row)) ||
      !add(bytes,1,HistoryRows::mask_bytes) ||
      !add(bytes,slots,2048) || !add(bytes,quotes,144) ||
      !add(bytes,fills,1280) || !add(bytes,reports+corrections,128) ||
      !add(bytes,corrections,64) || !add(bytes,c.partitions.size(),16384) ||
      !add(bytes,c.policy.permitted_pairs.size(),128)) return false;
  const U window=c.generation_orders ? c.generation_orders : c.active_slots;
  if ((slots-1)/window>UINT64_MAX-c.group.generation) return false;
  const auto pages=::sysconf(_SC_PHYS_PAGES),size=::sysconf(_SC_PAGESIZE);
  if (pages<=0 || size<=0 || !add(ceiling,pages,size)) return false;
  if (c.memory_budget_bytes) ceiling=std::min(ceiling,c.memory_budget_bytes);
  return bytes<=ceiling;
}

bool Group::initialize() {
  if (!on_owner()) return false;
  const auto& c=history_->config;
  const auto count=c.partitions.size();
  Budget budget;
  if (!budget.compute(c)) return false;
  planned_bytes_=budget.bytes;
  ceiling_bytes_=budget.ceiling;
  generation_=c.group.generation;
  window_=c.generation_orders ? c.generation_orders : c.active_slots;
  segments_.reserve((budget.slots-1)/window_+1);
  work_.reserve(c.active_slots);
  free_.reserve(c.active_slots);
  if (c.amendment_capacity) {
    amendments_.resize(budget.slots);
    fill_limits_.reserve(budget.fills);
    amendment_requests_=runtime::FixedIndexV1<1>(c.amendment_capacity);
    amendment_answers_=runtime::FixedIndexV1<1>(c.amendment_capacity);
  }
  fills_.reserve(budget.fills);
  fills_.resize(std::min(c.prefault_rows/3,budget.fills));
  fills_.clear();
  day_=c.partitions.front().scope.trading_day;
  strategies_=count;
  std::set<U> orders,plans,holds;
  std::map<U,U> limits,intents;
  struct Feed { U index,venue,instrument,capacity; };
  std::map<std::tuple<U,U,U>,Feed> feeds;
  std::map<std::tuple<U,U,U>,U> streams;
  struct StreamBudget { bool correction; U capacity; };
  std::vector<StreamBudget> stream_budgets;
  auto stream=[&](U producer,U partition,U epoch,bool correction)->std::optional<U> {
    const auto [it,fresh]=streams.try_emplace({producer,partition,epoch},streams.size());
    if (fresh) stream_budgets.push_back({correction,0});
    if (stream_budgets[it->second].correction!=correction) return {};
    return it->second;
  };
  accounts_=runtime::FixedIndexV1<1>(count);
  instruments_=runtime::FixedIndexV1<3>(count);
  reserved_.resize(count);
  positions_.resize(count);
  const U slots=budget.slots;
  for (const auto& p:c.partitions) {
    const auto& s=p.scope;
    const auto& q=p.strategy;
    if (!s.tenant_id || s.tenant_id!=c.group.tenant || s.trading_day!=day_ ||
        !contracts::TradingDayV1{p.reference.calendar.id,p.reference.calendar.revision,
                                std::uint32_t(day_)}.valid() || day_>UINT32_MAX ||
        q.source!=strategy_sim::QuoteSourceV1{s.tenant_id,s.feed_id,s.feed_partition,s.feed_epoch} ||
        q.account!=s.account_id || q.venue!=s.venue_id || q.instrument!=s.instrument_id ||
        q.book!=s.book_id || !s.venue_session_id || !s.producer_id || !s.partition_key || !s.epoch ||
        !p.order || !p.revision || !p.reservation || !p.plan || !p.limit ||
        !p.correction_producer || !p.correction_epoch || !p.correction_capacity ||
        !orders.insert(p.order).second ||
        !plans.insert(p.plan).second || !holds.insert(p.reservation).second ||
        !q.max_sequence || p.order_capacity>q.max_sequence ||
        (c.internal_session && c.internal_session==s.venue_session_id) ||
        c.internal_producer==s.producer_id || c.internal_producer==p.correction_producer) return false;
    if (p.promotion && (p.promotion->manifest.stage!=runtime::PluginRolloutStageV1::PromotionCandidate ||
        !p.promotion->manifest.generation || p.promotion->manifest.last_sequence>q.max_sequence ||
        std::ranges::all_of(p.promotion->approval_digest,[](auto x){return !x;}))) return false;
    if (q.intent_id_base>UINT64_MAX-q.max_sequence) return false;
    const auto [range,unique]=intents.emplace(q.intent_id_base,q.intent_id_base+q.max_sequence);
    if (!unique || (range!=intents.begin() && std::prev(range)->second>range->first) ||
        (std::next(range)!=intents.end() && range->second>std::next(range)->first)) return false;
    auto& feed=feeds.try_emplace({s.feed_id,s.feed_partition,s.feed_epoch},
        Feed{feeds.size(),s.venue_id,s.instrument_id,0}).first->second;
    if (feed.venue!=s.venue_id || feed.instrument!=s.instrument_id) return false;
    feed.capacity=std::max(feed.capacity,q.max_sequence);
    const auto [limit,fresh]=limits.emplace(s.account_id,p.limit);
    if (limit->second!=p.limit) return false;
    if (fresh && !accounts_.insert({s.account_id},accounts_.size())) return false;
    const runtime::FixedIndexV1<3>::Key key{s.account_id,s.venue_id,s.instrument_id};
    if (!instruments_.find(key) && !instruments_.insert(key,instruments_.size())) return false;
  }
  // Allocate deterministic IDs above all caller-supplied first IDs. Stable
  // locations retain old reports and corrections after the next admission.
  U next_order=*orders.rbegin(),next_plan=*plans.rbegin(),next_hold=*holds.rbegin();
  if (std::max({next_order,next_plan,next_hold})>=UINT64_MAX-(slots-count)) return false;
  quote_rows_.resize(feeds.size());
  for (const auto& item:feeds) quote_rows_[item.second.index].resize(item.second.capacity);
  lanes_.resize(slots);
  // Only user-provided first IDs can be sparse. Generated IDs and their
  // permanent history lanes advance together, independent of slot reuse.
  last_configured_order_=next_order;
  orders_=runtime::FixedIndexV1<1>(count);
  cancel_ids_=runtime::FixedIndexV1<1>(2*slots);
  U extra=count;
  U warm_quotes=c.prefault_rows/3;
  for (U root=0;root<count;++root) {
    auto p=c.partitions[root];
    const auto& s=p.scope;
    const auto reports=stream(s.producer_id,s.partition_key,s.epoch,false);
    const auto corrections=stream(p.correction_producer,s.partition_key,p.correction_epoch,true);
    if (!reports || !corrections) return false;
    const auto parents=p.order_capacity ? p.order_capacity : p.strategy.max_sequence;
    // These sums are subsets of the checked totals in Budget::compute.
    stream_budgets[*reports].capacity+=parents*(p.strategy.lots*(1+p.correction_capacity)+2);
    stream_budgets[*corrections].capacity+=parents*p.correction_capacity;
    const auto first_extra=extra;
    std::shared_ptr<Partition::Book> book;
    for (U n=0;n<parents;++n) {
      const U lane=n ? extra++ : root;
      if (n) {
        p.order=++next_order;
        p.plan=++next_plan;
        p.reservation=++next_hold;
      }
      // The first caller-supplied token may not be contiguous with
      // generated tokens. Share one contiguous OMS for the remaining IDs.
      if (n<=1) {
        const U length=n ? parents-1 : 1;
        const U exec=length*p.strategy.lots*(1+p.correction_capacity);
        book=std::make_shared<Partition::Book>();
        book->state.reset(new PreallocatedRiskOmsV1(
            PreallocatedRiskOmsV1::ReplayCapacity{0,length,exec},
            1,length,length,length,length,p.reservation,exec,1));
        if (!book->state->preload_limit({s.tenant_id,s.account_id,s.instrument_id},p.limit)) return false;
      }
      auto l=std::make_unique<Partition>(c.partitions[root],p,book);
      if (!n) l->evaluator=std::make_unique<strategy_sim::InMemoryQuoteEvaluatorV1>(p.strategy,p.reference);
      l->root=root;
      l->extra=first_extra;
      l->account=*accounts_.find({s.account_id});
      l->instrument=*instruments_.find({s.account_id,s.venue_id,s.instrument_id});
      l->reports_source=*reports;
      l->corrections_source=*corrections;
      if (!n) {
        l->feed=feeds.at({s.feed_id,s.feed_partition,s.feed_epoch}).index;
        const auto warm=std::min(warm_quotes/(count-root),p.strategy.max_sequence);
        if (!l->evaluator->preallocate_history({},warm)) return false;
        warm_quotes-=warm;
      }
      if ((!n && !orders_.insert({p.order},lane)) || !cancel_ids_.insert({p.plan},0) ||
          !l->oms.preload_order({s.tenant_id,p.order,p.revision,s.account_id,s.venue_id,
                                 s.instrument_id,p.strategy.lots,p.strategy.side}) || ((!n || n+1==parents) && !l->oms.seal())) return false;
      if (!n || n+1==parents) {
        // As in InMemoryExecutionV1, this private book never grants GRC1 claims.
        l->oms.route_claim_state_.store(PreallocatedRiskOmsV1::kRouteFrozen);
        l->oms.causal_transition_frozen_=true;
      }
      lanes_[lane]=std::move(l);
    }
  }
  sources_.reserve(streams.size());
  for (const auto& stream_budget:stream_budgets)
    sources_.emplace_back(stream_budget.correction ? 1 : 2,stream_budget.capacity);
  executions_=runtime::FixedIndexV1<3>(budget.fills);
  corrections_=runtime::FixedIndexV1<3>(budget.corrections);
  acknowledgements_=runtime::FixedIndexV1<3>(slots);
  pair_events_=runtime::FixedIndexV1<1>(slots);
  pair_executions_=runtime::FixedIndexV1<1>(slots);
  pairs_.resize(slots);
  history_->rows.reserve(budget.events);
  history_->rows.warm_next(c.prefault_rows);
  writer_=std::make_unique<Writer>();
  writer_->pins=header(c);
  return true;
}

std::optional<Group::Generation> Group::generation_state(Word id) const {
  if (!on_owner()) return {};
  const U first=history_->config.group.generation;
  if (id<first || id-first>=segments_.size()) return {};
  const auto& segment=segments_[id-first];
  return Generation{segment.start,segment.admitted,segment.active};
}

std::optional<Group::Capacity> Group::capacity(Word strategy) const noexcept {
  if (!on_owner() || strategy>=strategies_) return {};
  const auto& root=*lanes_[strategy];
  const auto& cfg=root.cfg;
  const auto& rows=history_->rows;
  return Capacity{slot_capacity(),active_count(),
      cfg.order_capacity ? cfg.order_capacity : cfg.strategy.max_sequence,root.opened,
      cfg.strategy.max_sequence,root.evaluator->seen_count(),rows.capacity(),rows.size(),
      planned_bytes_,ceiling_bytes_,rows.unused_bytes(),rows.retained_bound()};
}

U Group::slot_capacity() const {
  return on_owner() ? history_->config.active_slots : 0;
}

std::optional<Group::Slot> Group::active_slot(Word lane) const {
  if (!on_owner() || lane>=lanes_.size()) return {};
  const auto index=lanes_[lane]->slot;
  if (index>=work_.size() || work_[index].lane!=lane) return {};
  return Slot{index,work_[index].generation};
}

std::optional<U> Group::order_lane(Word strategy,Word ordinal) const {
  if (!on_owner() || strategy>=strategies_ || ordinal>=lanes_[strategy]->opened) return {};
  return ordinal ? lanes_[strategy]->extra+ordinal-1 : strategy;
}

std::optional<U> Group::find_order(Word id) const {
  if (!on_owner()) return {};
  if (id>last_configured_order_) {
    const auto offset=id-last_configured_order_-1;
    if (offset>=lanes_.size()-strategies_) return {};
    const auto lane=strategies_+offset;
    const auto& entry=*lanes_[lane];
    if (entry.order!=id || !entry.plan.intent_id) return {};
    return lane;
  }
  const auto lane=orders_.find({id});
  if (!lane || !lanes_[*lane]->plan.intent_id) return {};
  return *lane;
}

std::optional<U> Group::account_reserved(Word account) const {
  if (!on_owner()) return {};
  auto i=accounts_.find({account});
  if (!i) return {};
  return reserved_[*i];
}

std::optional<std::int64_t> Group::position(Word account,Word venue,Word instrument) const {
  if (!on_owner()) return {};
  auto i=instruments_.find({account,venue,instrument});
  if (!i) return {};
  return positions_[*i];
}

std::optional<BusinessBalanceV1> Group::balance(Word lane) const {
  if (!on_owner() || lane>=lanes_.size()) return {};
  const auto& l=*lanes_[lane];
  const auto& s=l.cfg.scope;
  auto result=l.view;
  result.revoked=lanes_[l.root]->view.revoked;
  if (l.plan.intent_id) {
    const auto hold=l.oms.hold_view(s.tenant_id,l.reservation);
    const auto order=l.oms.order_view(s.tenant_id,l.order);
    if (!hold || !order || hold->order!=l.order) return {};
    result.reserved=hold->lots+hold->cancelled_lots;
    result.position=l.cfg.strategy.side==Side::Buy ?
        std::int64_t(order->executed) : -std::int64_t(order->executed);
  }
  return result;
}

runtime::QueueStatusV1 Group::poll_quote(Word strategy,QuoteInbox& inbox,std::size_t spins,bool warm) noexcept {
  using Status=runtime::QueueStatusV1;
  if (!on_owner()) return Status::WrongThread;
  if (strategy>=strategies_ || stopped_ || isolated_) return Status::InvalidConfig;
  auto status=inbox.front().status;
  if (status!=Status::Empty || !spins) return status;
  if (warm) warm_next(strategy);
  // Check the consumer binding only at the boundaries. Between checks,
  // touch only the head/tail cache lines and leave published slots alone.
  for (std::size_t n=0;n<spins && !inbox.pending();++n) {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#endif
  }
  return inbox.front().status;
}

void Group::warm_next(Word strategy) noexcept {
  if (!on_owner() || stopped_ || isolated_ || strategy>=strategies_) return;
  const auto& root=*lanes_[strategy];
  const auto capacity=root.cfg.order_capacity ? root.cfg.order_capacity : root.cfg.strategy.max_sequence;
  if (root.opened>=capacity) return;
  const auto& next=*lanes_[root.opened ? root.extra+root.opened-1 : strategy];
  auto& oms=next.oms;
  const auto touch=[](const auto& value) {
    const auto bytes=std::as_bytes(std::span{&value,1});
    (void)*static_cast<const volatile std::byte*>(bytes.data());
#if defined(__GNUC__) || defined(__clang__)
    for (std::size_t i=0;i<bytes.size();i+=64) __builtin_prefetch(bytes.data()+i);
    __builtin_prefetch(&bytes.back());
#endif
  };
  touch(next);
  touch(*root.evaluator);
  touch(next.cfg.strategy);
  if (!free_.empty()) touch(work_[free_.back()]);
  const auto& s=next.cfg.scope;
  const std::array<Word,3> key{s.tenant_id,s.account_id,s.instrument_id};
  if (const auto limit=oms.limit_index_.find(key)) touch(oms.limits_[*limit]);
  if (const auto pos=oms.position_index_.find(key)) touch(oms.positions_[*pos]);
  if (const auto slot=oms.order_index_.find({next.cfg.scope.tenant_id,next.order}))
    touch(oms.orders_[*slot]);
  // A cache hint may skip the second page of a split slot. Read the
  // initialized trailing flags too, without inspecting an absent payload.
  if (oms.hold_index_.size()<oms.holds_.size()) {
    const auto& hold=oms.holds_[oms.hold_index_.size()];
    touch(hold);
    (void)*static_cast<const volatile bool*>(&hold.used);
  }
  if (oms.risk_command_index_.size()<oms.receipts_.size()) {
    const auto& receipt=oms.receipts_[oms.risk_command_index_.size()];
    touch(receipt);
    const volatile bool has_hold=receipt.result.hold.has_value();
    (void)has_hold;
  }
  oms.risk_command_index_.warm_next();
  oms.oms_command_index_.warm_next();
  oms.intent_index_.warm_next();
  oms.hold_index_.warm_next();
  const auto seen=root.evaluator->seen_count();
  if (seen<quote_rows_[root.feed].size()) touch(quote_rows_[root.feed][seen]);
  // Never access unconstructed storage or modify the immutable prefix.
  // The writer only sees the released count and stable addresses.
  history_->rows.warm_next(3);
  history_->rows.prefetch_next(2); // Upcoming quote and submission.
}

Step Group::quote(Word i,const Quote& q,Word evaluated,Word now,const Evidence* proof) {
  return evaluate_quote(i,q,evaluated,now,proof,false);
}
Step Group::evaluate_quote(Word i,const Quote& q,Word evaluated,Word now,
                           const Evidence* proof,bool observe_only) {
  if (!on_owner() || i>=strategies_) return Step::Refused;
  if (isolated_) return Step::Isolated;
  const auto& root=*lanes_[i];
  const auto& cfg=root.cfg;
  if (q.source!=cfg.strategy.source || q.venue!=cfg.strategy.venue ||
      q.instrument!=cfg.strategy.instrument || stopped_ || !now) return Step::Refused;
  if (now<now_) return Step::Refused;
  now_=now;
  if (bool(proof)!=bool(cfg.promotion &&
      runtime::plugin_rollout_selects_v1(cfg.promotion->manifest,q.sequence))) return Step::Refused;
  Event e{Op::Quote,root.opened ? root.extra+root.opened-1 : i,now};
  // The outer owner may withhold capacity. Persist that decision so replay
  // advances the input stream without synthesizing an order.
  e.id=observe_only;
  e.book=q;
  e.evaluated=evaluated;
  if (proof) {
    const auto& v=proof->approved_evaluation();
    if (!cfg.promotion || v.approval!=*cfg.promotion || v.source_sequence!=q.sequence ||
        !proof->matches(q,cfg.strategy,evaluated)) return Step::Refused;
    e.generation=v.approval.manifest.generation;
    e.signal=proof->signal_value();
  }
  const auto& rows=quote_rows_[root.feed];
  const U prior=q.sequence && q.sequence<=rows.size() ? rows[q.sequence-1] : 0;
  if (prior && Event::decode(history_->rows[prior-1].input).book!=q) {
    isolated_=true;
    return Step::Isolated;
  }
  if (prior && q.sequence<=root.evaluator->seen_count()) return Step::Replay;
  if (takeover_barrier_ && (q.exchange_time_ns<takeover_barrier_ ||
                            q.receive_time_ns<=takeover_barrier_)) return Step::Refused;
  if (q.sequence>cfg.strategy.max_sequence) return Step::Refused;
  if (root.opened>=(cfg.order_capacity ? cfg.order_capacity : cfg.strategy.max_sequence))
    return Step::Refused;
  return turn(e);
}

Step Group::confirm(Word buy,Word sell,const InternalPairV1& pair,Word now) {
  Event e{Op::Pair,buy,now,sell};
  e.pair=pair;
  return turn(e);
}

Step Group::submit(Word lane,Word now,Fact& output) {
  return turn({Op::Submit,lane,now},&output);
}
Step Group::cancel(Word lane,Word request,Word now,Fact& output) {
  return turn({Op::Cancel,lane,now,0,request},&output);
}
Step Group::protective_cancel(Word lane,Word request,Word now,CancelAuthority a,Fact& output) {
  output={};
  if (!on_owner() || stopped_ || recovered_ || reports_only_ || isolated_ || closed_ ||
      lane>=lanes_.size() || !request || !now || now<now_) return Step::Refused;
  const auto& l=*lanes_[lane];
  const auto& b=l.view;
  if (l.slot!=UINT64_MAX || !l.corrections || !b.sent || b.rejected || b.cancelled ||
      b.external>=l.plan.lots) return Step::Refused;
  if (b.cancel_id) return b.cancel_id==request ? Step::Replay : Step::Refused;
  const Fact original{0,Kind::Submit,l.plan,l.quote,0,l.plan_id,0,0,l.plan.lots,0};
  const auto remaining=a.receiver.protective_remaining(
      a.connection,a.term,l.cfg.scope,original,request,now);
  if (!remaining) return Step::Refused;
  // Record the observed working quantity and term for audit. They must
  // never change the local economic book, even if the receiver disagrees.
  Event e{Op::Cancel,lane,now,remaining,request};
  e.generation=a.term;
  return turn(e,&output);
}
Step Group::report(Word lane,const MemoryScopeV1& s,const Fact& f,Word now) {
  if (!on_owner() || lane>=lanes_.size()) return Step::Refused;
  if (lanes_[lane]->cfg.scope!=s) return Step::Refused;
  Event e{Op::Report,lane,now};
  e.fact=f;
  return turn(e);
}
Step Group::correct(Word lane,const Correction& c,Word now) {
  Event e{Op::Correction,lane,now};
  e.correction=c;
  return turn(e);
}
Step Group::withdraw(Word lane,Word now) { return turn({Op::Withdraw,lane,now}); }
Step Group::revoke(Word lane,Word now) { return turn({Op::Revoke,lane,now}); }
Step Group::close_day(Word day,Word now) { return turn({Op::Close,0,now,0,day}); }

Step Group::turn(const Event& e,Fact* output,const AmendCapture* capture) {
  if (output) *output={};
  if (!on_owner() || stopped_ || e.lane>=lanes_.size() || !e.now || e.now<now_) return Step::Refused;
  runtime::HotPathIoScopeV1 hot;
  now_=e.now;
  // Full execution permanently retires the work slot. A revision can
  // restore a hold but cannot resurrect ordinary cancel rights. Private
  // replay has no output and can still reconstruct legacy archives.
  if (output && e.op==Op::Cancel && !e.peer && !lanes_[e.lane]->view.cancel_id &&
      !active_slot(e.lane)) return Step::Refused;
  if (history_->rows.size()>=history_->rows.capacity()) {
    isolated_=true;
    return Step::Isolated;
  }
  Fact request{};
  const auto result=e.op==Op::Amend || e.op==Op::AmendAccepted || e.op==Op::AmendRejected ?
      amend(e,capture) : transition(e,request);
  if (result==Step::Refused || result==Step::Replay) return result;
  if (result==Step::Isolated || !publish(e,result,request)) {
    isolated_=true;
    return Step::Isolated;
  }
  if (output) *output=request;
  return result;
}

bool Group::publish(const Event& e,Step result,const Fact& request) {
  const auto record=[&](U i,auto& at) {
    auto b=balance(i);
    if (!b) return false;
    const auto filled=b->internal+b->external;
    auto& l=*lanes_[i];
    reserved_[l.account]=reserved_[l.account]-l.prior_reserved+b->reserved;
    positions_[l.instrument]+=b->position-l.prior_position;
    auto& book=*l.book;
    book.reserved=book.reserved-l.prior_reserved+b->reserved;
    book.position+=b->position-l.prior_position;
    const auto& scope=l.cfg.scope;
    if (l.oms.reserved_lots({scope.tenant_id,scope.account_id,scope.instrument_id})!=book.reserved ||
        l.oms.position_lots(scope.tenant_id,scope.account_id,scope.instrument_id).value_or(0)!=book.position)
      return false;
    l.prior_reserved=b->reserved;
    l.prior_position=b->position;
    if (filled+b->reserved+b->withdrawn!=(l.plan.intent_id ? l.cfg.strategy.lots : 0) ||
        b->position!=(l.cfg.strategy.side==Side::Buy ? std::int64_t(filled) : -std::int64_t(filled)))
      return false;
    if (l.slot!=UINT64_MAX && !b->reserved) {
      if (work_[l.slot].lane!=i) return false;
      auto& segment=segments_[work_[l.slot].generation-history_->config.group.generation];
      if (!segment.active) return false;
      --segment.active;
      work_[l.slot].lane=UINT64_MAX;
      free_.push_back(l.slot);
      l.slot=UINT64_MAX;
    }
    for (U w:std::array<U,11>{b->internal,b->external,b->reserved,b->notional_ticks,
           b->cancel_id,U(b->position),b->sent,b->accepted,b->cancelled,b->rejected,b->revoked})
      *at++=w;
    return true;
  };
  const auto encode=[&](Row& row) {
    auto& r=row.result;
    auto at=r.begin();
    *at++=U(result);
    if (!record(e.lane,at) || (e.op==Op::Pair && !record(e.peer,at))) return false;
    if (result==Step::Withdrawn) *at++=lanes_[e.lane]->view.withdrawn;
    // turn() starts with an empty request. Only a generated outbound
    // command needs to replace the canonical zeros supplied by append().
    static_assert(memory_route_words_v1(Fact{})==MemoryRouteWordsV1{});
    if (request.kind!=Kind{}) {
      const auto words=memory_route_words_v1(request);
      std::copy(words.begin(),words.end(),at);
    }
    if (result==Step::Reserved && (history_->config.generation_orders ||
        history_->config.active_slots!=default_daily_order_slots_v1)) {
      r[46]=generation_;
      r[47]=lanes_[e.lane]->slot;
    }
    e.encode(row.input);
    return true;
  };
  if (!history_->rows.append(encode)) return false;
  writer_->publish(history_->rows);
  return true;
}

Step Group::transition(const Event& e,Fact& out) {
  auto& l=*lanes_[e.lane];
  auto& b=l.view;
  const auto& c=l.cfg;
  const auto& s=c.scope;
  auto& root=*lanes_[l.root];
  if (e.op==Op::Revoke) {
    if (e.lane!=l.root) return Step::Refused;
    if (b.revoked) return Step::Replay;
    b.revoked=true;
    return Step::Revoked;
  }
  if (e.op==Op::Close) {
    if (closed_ || e.id<=day_ || e.id>UINT32_MAX ||
        !contracts::TradingDayV1{c.reference.calendar.id,c.reference.calendar.revision,
                                 std::uint32_t(e.id)}.valid()) return Step::Refused;
    closed_=true;
    day_=e.id;
    return Step::DayClosed;
  }
  if (e.op==Op::Report) return receive(e);
  if (e.op==Op::Correction) return revise(e);
  if (e.op==Op::Withdraw) {
    if (b.withdrawn) return Step::Replay;
    if (isolated_ || recovered_ || b.sent || !l.plan.intent_id ||
        b.internal>=c.strategy.lots) return Step::Refused;
    const auto remaining=c.strategy.lots-b.internal;
    if (!l.oms.withdraw_unsent(s.tenant_id,l.reservation,remaining)) return Step::Isolated;
    b.withdrawn=remaining;
    return Step::Withdrawn;
  }
  if (e.op==Op::Cancel) {
    if (bool(e.peer)!=bool(e.generation) || (e.peer &&
        (e.peer>l.plan.lots || l.slot!=UINT64_MAX || !l.corrections))) return Step::Refused;
    if (reports_only_ || !b.sent || !e.id || e.id==l.plan_id || b.rejected || b.cancelled ||
        b.external==l.plan.lots) return Step::Refused;
    if (b.cancel_id) return b.cancel_id==e.id ? Step::Replay : Step::Refused;
    if (l.amended_full || cancel_ids_.find({e.id}) || (!amendments_.empty() &&
        (amendment_requests_.find({e.id}) || amendments_[e.lane].pending.request)))
      return Step::Refused;
    if (l.oms.begin_external_cancel(s.tenant_id,l.reservation,e.id)!=CancelRequestStatusV1::Accepted ||
        !cancel_ids_.insert({e.id},e.lane)) return Step::Isolated;
    b.cancel_id=e.id;
    out={0,Kind::CancelRequest,l.plan,l.quote,0,e.id,0,e.id,0,0};
    return Step::CancelRequested;
  }
  if (isolated_ || closed_ || root.view.revoked || b.withdrawn) return Step::Refused;
  if (recovered_) return e.op==Op::Submit && b.sent ? Step::Replay : Step::Refused;
  if (e.op==Op::Pair) return match(e);
  if (e.op==Op::Submit) {
    if (b.sent) return Step::Replay;
    if (reserved_[l.account]>c.limit || !l.plan.intent_id || b.internal>=c.strategy.lots || !active_slot(e.lane) || !work_[l.slot].expiry.fresh(e.now,0))
      return Step::Refused;
    l.plan.lots=c.strategy.lots-b.internal;
    b.sent=true;
    out={0,Kind::Submit,l.plan,l.quote,0,l.plan_id,0,0,l.plan.lots,0};
    return Step::Submitted;
  }
  if (e.op!=Op::Quote || l.plan.intent_id || e.book.trading_day.yyyymmdd!=day_) return Step::Refused;
  const auto& q=e.book;
  const MemoryDispatchTimeV1 expiry{q.exchange_time_ns,q.receive_time_ns,e.evaluated,c.strategy.max_age_ns};
  if (!expiry.fresh(e.now,0)) return Step::Refused;
  const bool selected=c.promotion && runtime::plugin_rollout_selects_v1(c.promotion->manifest,q.sequence);
  // Non-selected observations advance continuity but cannot route.
  if ((selected && e.generation!=c.promotion->manifest.generation) ||
      (!selected && e.generation)) return Step::Refused;
  if (e.lane!=(root.opened ? root.extra+root.opened-1 : l.root)) return Step::Refused;
  auto& rows=quote_rows_[root.feed];
  if (q.source!=c.strategy.source || !q.sequence || q.sequence>rows.size()) return Step::Isolated;
  auto& prior=rows[q.sequence-1];
  if (prior) {
    if (Event::decode(history_->rows[prior-1].input).book!=q) return Step::Isolated;
  } else prior=history_->rows.size()+1;
  auto decision=root.evaluator->evaluate(q,e.evaluated);
  using Q=strategy_sim::QuoteDecisionStatusV1;
  if (decision.status==Q::ReplayCandidate || decision.status==Q::ReplayNoSignal) return Step::Replay;
  if (decision.status!=Q::Candidate && decision.status!=Q::NoSignal) return Step::Isolated;
  if (c.promotion) {
    if (!selected) return Step::Observed;
    decision=strategy_sim::derive_promoted_quote_decision_v1(c.strategy,q,decision,e.signal);
  }
  if (e.id>1) return Step::Isolated;
  if (e.id || decision.status==Q::NoSignal) return Step::Observed;
  if (!decision.intent) return Step::Isolated;
  const U held=reserved_[l.account];
  if (held>c.limit || c.strategy.lots>c.limit-held) return Step::Observed;
  if (free_.empty() && work_.size()==slot_capacity()) return Step::Observed;
  const auto prepared=l.oms.prepare_causal({l.plan_id,l.reservation,*decision.intent,l.order,c.revision,l.reservation});
  if (prepared.status()==RiskOmsStatusV1::LimitExceeded) return Step::Observed;
  if (prepared.status()!=RiskOmsStatusV1::Ready || !prepared.prospective_token() ||
      l.oms.apply(prepared).status!=RiskOmsStatusV1::Applied) return Step::Isolated;
  ++root.opened;
  if (segments_.empty() || segments_.back().admitted==window_) {
    generation_=history_->config.group.generation+segments_.size();
    segments_.push_back({history_->rows.size()+1,0,0});
  }
  ++segments_.back().admitted;
  ++segments_.back().active;
  Work work{*decision.intent,expiry,e.lane,generation_};
  work.intent.risk_admission_token=*prepared.prospective_token();
  if (free_.empty()) {
    l.slot=work_.size();
    work_.push_back(work);
  } else {
    l.slot=free_.back();
    free_.pop_back();
    work_[l.slot]=work;
  }
  l.quote=q.sequence;
  l.plan={l.plan_id,work.intent.intent_id,s.tenant_id,s.account_id,l.order,c.revision,l.reservation,
      s.venue_id,s.instrument_id,c.strategy.lots,work.intent.risk_admission_token,c.strategy.side,
      c.strategy.threshold_ticks,s.venue_session_id};
  return Step::Reserved;
}
} // namespace gtrader::execution_projection

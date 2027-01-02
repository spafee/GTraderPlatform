#include "memory_business_internal.hpp"
#include "counter_cash_v1.hpp"
#include <algorithm>
#include <initializer_list>
#include <map>
#include <numeric>
#include <gtrader/gateway_sim/simulated_fill_v1.hpp>

namespace gtrader::execution_projection {
using namespace business;
using Group=MemoryBusinessGroupV1;
using Replay=Group::Replay;

namespace {
auto receiver_identity(const MemoryScopeV1& s) {
  return std::array<std::uint64_t,13>{s.tenant_id,s.account_id,s.venue_id,s.instrument_id,
      s.venue_session_id,s.producer_id,s.partition_key,s.epoch,s.trading_day,s.book_id,
      s.feed_id,s.feed_partition,s.feed_epoch};
}
}

Group::CounterComparison Group::compare_counter_facts(
    std::span<const FencedCounterV1::History> histories) const {
  if (runtime::HotPathIoScopeV1::active() || !on_owner() || !stopped_) return {};
  return compare_counter_image(histories);
}

Group::CounterComparison Group::compare_counter_image(
    std::span<const FencedCounterV1::History> histories) const try {
  if (isolated_ || histories.size()>strategies_) return {};
  std::map<std::array<Word,13>,Word> receivers;
  for (Word i=0;i<histories.size();++i) {
    const auto& cut=histories[i].cut;
    if (!cut.term || cut.isolated || !receivers.emplace(receiver_identity(cut.scope),i).second) return {};
  }
  // Every configured scope, including idle ones, needs exactly one receipt.
  std::vector<Word> receiver(strategies_),next(histories.size());
  std::vector<bool> used(histories.size());
  for (Word r=0;r<strategies_;++r) {
    const auto found=receivers.find(receiver_identity(history_->config.partitions[r].scope));
    if (found==receivers.end()) return {};
    receiver[r]=found->second;
    used[found->second]=true;
  }
  if (std::ranges::find(used,false)!=used.end()) return {};
  // Reconstruct the raw venue view independently of internal matches,
  // corrections and the owner's conservative hold for possible late fills.
  struct Totals {
    Word orders{},reserved{};
    std::int64_t position{};
  };
  std::vector<Totals> totals(histories.size());
  std::vector<Word> outstanding(lanes_.size());
  CounterComparison result{};
  for (Word i=0;i<history_->rows.size();++i) {
    const auto row=history_->rows[i];
    const auto op=Op(row.input[0]);
    if (op!=Op::Submit && op!=Op::Cancel && op!=Op::Report) continue;
    const auto route=receiver[lanes_[row.input[1]]->root];
    const auto facts=histories[route].facts();
    // One primary balance (11 words) follows the outcome, then the
    // request. The input of an external report holds its original Fact.
    const auto expected=op==Op::Report ? Event::decode(row.input).fact :
        memory_route_from_words_v1(std::span{row.result}.subspan<12,23>());
    auto& ordinal=next[route];
    if (ordinal==facts.size() || facts[ordinal]!=expected) {
      result.first_conflict=writer_->pins.size()+i+1;
      const auto& plan=expected.plan;
      result.first={{},0,result.first_conflict,plan.account_id,plan.venue_id,
                    plan.instrument_id,plan.order_id,"receiver.fact"};
      return result;
    }
    auto& total=totals[route];
    auto& open=outstanding[row.input[1]];
    switch (expected.kind) {
      case MemoryRouteKindV1::Submit:
        ++total.orders;
        open=expected.plan.lots;
        total.reserved+=open;
        break;
      case MemoryRouteKindV1::Fill: {
        const auto lots=std::int64_t(expected.lots);
        total.position+=expected.plan.side==contracts::Side::Buy ? lots : -lots;
        // Late fills after a cancellation cannot release a second hold.
        if (open) {
          open-=expected.lots;
          total.reserved-=expected.lots;
        }
        break;
      }
      case MemoryRouteKindV1::Rejected:
      case MemoryRouteKindV1::Cancelled:
        total.reserved-=open;
        open=0;
        break;
      case MemoryRouteKindV1::Accepted:
      case MemoryRouteKindV1::CancelRequest:
        break;
    }
    ++ordinal;
    ++result.compared;
  }
  for (Word r=0;r<histories.size();++r) {
    const auto& cut=histories[r].cut;
    if (next[r]!=cut.facts || totals[r].orders!=cut.orders ||
        totals[r].position!=cut.position || totals[r].reserved!=cut.reserved) {
      result.first_conflict=writer_->pins.size()+history_->rows.size()+1;
      // This is an end-state comparison, not an extra event in the archive.
      result.first={{},0,0,cut.scope.account_id,cut.scope.venue_id,cut.scope.instrument_id,0,"receiver.cut"};
      return result;
    }
  }
  result.complete=true;
  return result;
} catch (const std::bad_alloc&) { return {}; }

// Indices refer only to our immutable, independently verified input image.
// No historical Fact can be retrieved via the public cursor.
struct Replay::Domain {
  std::shared_ptr<const Group::History> source;
  std::unique_ptr<Group> owner;
  std::unique_ptr<runtime::OwnerReplayV1<Word,Word>> timeline;
  std::optional<SettlementEvent> observation;
  Word pins{};
  runtime::ReplaySealV1 archive{};
  std::vector<Word> filled;

  bool apply(const runtime::EventEnvelopeV1& envelope,Word index,runtime::BusinessClockV1 clock) {
    observation.reset();
    const auto saved=source->rows[index];
    const auto event=Event::decode(saved.input);
    if (event.now!=clock.now_ns() || envelope.event_id!=pins+index+1 ||
        owner->history_->rows.size()!=index) return false;
    // Inputs have passed private replay and exact byte comparison at open.
    const auto executed=[&](Word lane) {
      const auto& view=owner->lanes_[lane]->view;
      return view.internal+view.external;
    };
    const auto first_before=executed(event.lane);
    const auto peer_before=event.op==Op::Pair ? executed(event.peer) : 0;
    const auto result=owner->turn(event);
    if (owner->history_->rows.size()!=index+1) return false;
    SettlementEvent next{owner->history_->config.group,envelope.event_id,event.now,
        owner->generation_,owner->day_,result,{},{},event.amendment};
    const auto leg=[&](Word lane)->std::optional<SettlementLeg> {
      const auto& p=*owner->lanes_[lane];
      const auto& s=p.cfg.scope;
      const auto balance=owner->balance(lane);
      const auto held=owner->account_reserved(s.account_id);
      const auto position=owner->position(s.account_id,s.venue_id,s.instrument_id);
      if (!balance || !held || *held>p.cfg.limit || !position) return {};
      return SettlementLeg{s.account_id,s.venue_id,s.instrument_id,p.order,p.reservation,
          *held,p.cfg.limit-*held,*position,*balance};
    };
    // Control events and no-signal observations do not book an order.
    if (event.op!=Op::Close && event.op!=Op::Revoke && result!=Step::Observed) {
      next.primary=leg(event.lane);
      if (!next.primary) return false;
    }
    if (event.op==Op::Pair) {
      next.peer=leg(event.peer);
      if (!next.peer) return false;
    }
    const auto update=[&](Word lane,Word before) {
      auto& gross=filled[owner->lanes_[lane]->account];
      const auto after=executed(lane);
      if (gross<before || after>UINT64_MAX-(gross-before)) return false;
      gross=gross-before+after;
      return true;
    };
    if (!update(event.lane,first_before) || (event.op==Op::Pair && !update(event.peer,peer_before)))
      return false;
    if ((index+1)%HistoryRows::block_size==0 && !runtime::HotPathIoScopeV1::active())
      owner->history_->rows.retire(index+1);
    observation=next;
    return true;
  }

  std::string_view compare(Word index) const {
    const auto& got=owner->history_->rows.back();
    const auto expected=source->rows[index];
    if (got.input!=expected.input) return "input";
    if (got.result[0]!=expected.result[0]) return "step";
    if (got.result!=expected.result) return "balance_or_request";
    return {};
  }
};

Replay::Replay():domain_(std::make_unique<Domain>()) {}
Replay::~Replay()=default;

std::shared_ptr<const void> Replay::BudgetPool::reserve(Word bytes) const {
  if (!bytes || runtime::HotPathIoScopeV1::active()) return {};
  auto left=available();
  do {
    if (bytes>left) return {};
  } while (!free_->compare_exchange_weak(left,left-bytes));
  // shared_ptr invokes this deleter even if allocating its control block fails.
  return {free_.get(),[credit=free_,bytes](auto*) { credit->fetch_add(bytes); }};
}

std::unique_ptr<Replay> Replay::open(const BusinessGroupConfigV1& config,
    const std::filesystem::path& path,const runtime::ReplaySealV1& seal,const BudgetPool* pool) {
  return open_impl(config,path,seal,pool,nullptr);
}

namespace {
constexpr U cursor_bytes=640;
}

std::unique_ptr<Replay> Replay::open_impl(const BusinessGroupConfigV1& config,
    const std::filesystem::path& path,const runtime::ReplaySealV1& seal,const BudgetPool* pool,
    std::unique_ptr<Group>* retained,std::optional<Word> live_bytes) try {
  if (runtime::HotPathIoScopeV1::active()) return {};
  Budget budget;
  if (!budget.compute(config) || seal.manifest!=manifest(config.group)) return {};
  // A public cursor has no running writers. Its timeline is destroyed
  // before report-only restart. Daily recovery can retain an active owner
  // alongside the cursor and keeps its existing full reservation.
  const auto spare=budget.ceiling-(retained ? budget.bytes : budget.replay_owner_bytes);
  if (seal.cut.attempted>spare/cursor_bytes) return {};
  if (live_bytes && (!retained || budget.bytes>*live_bytes ||
      budget.fills>(*live_bytes-budget.bytes)/sizeof(Word))) return {};
  std::shared_ptr<const void> reservation,owner_credit;
  if (pool) {
    if (!config.memory_budget_bytes || !(reservation=pool->reserve(config.memory_budget_bytes))) return {};
    if (retained && !live_bytes && !(owner_credit=pool->reserve(budget.bytes))) return {};
  } else if (retained) return {};
  auto original=std::unique_ptr<Group>(new Group(config));
  if (!original->restore(path,seal,nullptr) || original->history_->rows.empty()) return {};
  auto result=std::unique_ptr<Replay>(new Replay);
  auto& d=*result->domain_;
  d.archive=seal;
  d.pins=original->writer_->pins.size();
  // Public inspection cursors own an immutable image. The private daily
  // cursor retains the original owner. Only a preloaded checkpoint needs
  // an additional owner reservation while waiting for the final cut.
  if (!retained) original->history_->rows.freeze();
  original->history_->rows.retire(original->history_->rows.size());
  original->history_->recovery_reservation=owner_credit ? owner_credit : reservation;
  d.source=original->history_;
  if (!retained) original.reset();
  if (!owner_credit && d.source->rows.retained_bound(true)>spare-seal.cut.attempted*cursor_bytes)
    return {};
  if (!result->timeline_from(0)) return {};
  d.owner.reset(new Group(config));
  if (!d.owner->initialize()) return {};
  d.owner->history_->recovery_reservation=reservation;
  d.filled.resize(d.owner->reserved_.size());
  if (retained) *retained=std::move(original);
  return result;
} catch (...) { return {}; }

bool Replay::timeline_from(Word offset) {
  auto& d=*domain_;
  const auto& image=d.source->rows;
  if (offset>=image.size()) return false;
  d.timeline.reset();
  std::vector<runtime::OwnerRecordV1<Word,Word>> records;
  records.reserve(image.size()-offset);
  const auto scope=d.source->config.group;
  for (Word i=offset;i<image.size();++i) {
    const auto input=image[i].input;
    const auto id=d.pins+i+1;
    runtime::EventEnvelopeV1 envelope{id,scope.tenant,scope.partition,scope.generation,
                                     id,input[1]+1,input[0],1};
    // Cursor ordinals are local to this interval. Input, observation and
    // envelope retain absolute identities across equal-time boundaries.
    records.push_back({scope,envelope,i-offset+1,input[2],input[2],i,i});
  }
  d.timeline=std::make_unique<runtime::OwnerReplayV1<Word,Word>>(
      scope,runtime::ReplayCutV1{scope,records.size(),0},records);
  return !d.timeline->difference();
}

Group::Word Replay::business_rows() const { return domain_->source->rows.size(); }

bool Replay::extend_daily(Group& candidate,const std::filesystem::path& path,
                          const runtime::ReplaySealV1& seal,const BudgetPool& pool) {
  auto& d=*domain_;
  const auto offset=business_rows();
  Budget budget;
  if (!complete() || !candidate.on_owner() || !candidate.recovered_ || candidate.reservation_ ||
      candidate.history_!=d.source || d.owner->history_->rows.size()!=offset ||
      d.source->recovery_reservation.get()!=pool.free_.get() ||
      !budget.compute(d.source->config) || seal.manifest!=d.archive.manifest ||
      seal.cut.attempted<d.archive.cut.attempted ||
      seal.cut.attempted>(budget.ceiling-budget.bytes)/cursor_bytes) return false;
  // This owner is private, unclaimed and never activated. restore verifies
  // every final frame and compares every old row before applying any delta.
  // The independent cursor then replays just that same validated suffix.
  candidate.recovered_=false;
  if (!candidate.restore(path,seal,nullptr)) return false;
  d.archive=seal;
  return business_rows()==offset || timeline_from(offset);
}

Replay::Prefix Replay::verified_prefix() const {
  Prefix result;
  if (!runtime::HotPathIoScopeV1::active() && complete() && !difference())
    result.source_=domain_->source;
  return result;
}

bool Replay::extends(const Prefix& previous) const {
  if (runtime::HotPathIoScopeV1::active() || !previous.source_ || !complete() || difference())
    return false;
  const auto& prior=*previous.source_;
  const auto& next=*domain_->source;
  if (next.config!=prior.config || next.rows.size()<=prior.rows.size()) return false;
  for (Word i=0;i<prior.rows.size();++i)
    if (next.rows[i]!=prior.rows[i]) return false;
  return true;
}

bool Replay::can_resume(const BusinessGroupConfigV1& config) const {
  if (runtime::HotPathIoScopeV1::active() || !complete()) return false;
  // Business identity omits local memory limits and scheduling hints.
  // A retained owner cannot adopt a different local startup contract.
  const auto& prior=domain_->source->config;
  return prior==config && prior.memory_budget_bytes==config.memory_budget_bytes &&
      prior.prefault_rows==config.prefault_rows && prior.coalesce_archive==config.coalesce_archive;
}

std::unique_ptr<Group> Replay::resume_reports(std::unique_ptr<Replay> snapshot,
    const std::filesystem::path& final_archive,const runtime::ReplaySealV1& final_seal,
    const std::filesystem::path& next) try {
  if (runtime::HotPathIoScopeV1::active() || !snapshot || !snapshot->complete() || next.empty())
    return {};
  auto owner=std::move(snapshot->domain_->owner);
  // A verified prefix can outlive the timeline and share the same credit.
  // Keep the source alive through the check. If the cursor is its sole
  // holder, reset releases the image here before either writer can start.
  auto source=std::move(snapshot->domain_->source);
  snapshot.reset();
  if (source.use_count()>1 &&
      source->rows.retained_bound()>owner->ceiling_bytes_-owner->planned_bytes_) return {};
  source.reset();
  if (!owner->restore(final_archive,final_seal,nullptr)) return {};
  owner->reports_only_=true;
  if (!owner->start_writer(next,{})) return {};
  return owner;
} catch (...) { return {}; }

std::optional<Group::SettlementEvent> Replay::step() {
  auto& d=*domain_;
  if (!d.owner->on_owner() || !d.timeline->step(d)) return {};
  return d.observation;
}
bool Replay::warm_to(Word ordinal) {
  auto& d=*domain_;
  return d.owner->on_owner() && d.timeline->warm_to(d,ordinal);
}
void Replay::advance(Word elapsed,std::uint32_t speed) {
  auto& d=*domain_;
  if (d.owner->on_owner()) d.timeline->advance(d,elapsed,speed);
}
Group::Word Replay::source_history_bytes() const noexcept {
  return domain_->owner->on_owner() ? domain_->source->rows.retained_bound() : 0;
}

std::optional<Group::SettlementEvent> Replay::current() const {
  const auto& d=*domain_;
  if (!d.owner->on_owner() || d.timeline->difference()) return {};
  return d.observation;
}
static std::optional<Replay::Cash> projected_cash(const Replay::Funding& terms,U ordinal,
                                                  U lots,U working) {
  const auto result=detail::counter_cash({terms.opening_balance,terms.margin_per_lot,terms.fee_per_lot},
                                       lots,working,detail::PendingFees::ReserveWorking);
  if (!result) return {};
  return Replay::Cash{ordinal,lots,working,result->balance,result->available,
              result->used,result->frozen,result->commission,result->frozen_commission};
}
std::optional<Replay::Cash> Replay::funds(const Funding& terms) const {
  const auto& d=*domain_;
  if (!d.owner->on_owner() || !d.observation || d.timeline->difference() ||
      terms.group!=d.observation->group || !terms.currency.valid()) return {};
  const auto account=d.owner->accounts_.find({terms.account});
  if (!account) return {};
  for (const auto& route:d.owner->history_->config.partitions)
    if (route.scope.account_id==terms.account && route.reference.currency!=terms.currency)
      return {};
  return projected_cash(terms,d.observation->archive_ordinal,d.filled[*account],d.owner->reserved_[*account]);
}

Group::CounterComparison Replay::reconcile(const Reconciliation& proof) const try {
  if (runtime::HotPathIoScopeV1::active() || !complete() || difference()) return {};
  const auto& d=*domain_;
  const auto& owner=*d.owner;
  const auto& origin=proof.origin;
  // Device and inode are local to each replica. The immutable logical
  // prefix must agree even if the two files live on different hosts.
  if (!d.observation || origin.manifest!=d.archive.manifest ||
      origin.cut.scope!=d.observation->group || origin.cut.first_loss ||
      origin.file.length!=origin.file.file_size || origin.file.length!=d.archive.file.length ||
      origin.file.crc32!=d.archive.file.crc32 ||
      origin.cut.attempted!=d.observation->archive_ordinal ||
      proof.generation!=d.observation->generation || proof.trading_day!=d.observation->trading_day)
    return {};
  // Attach the cut only after it agrees with the independently replayed
  // image. Values are formatted on the cold mismatch path only.
  const auto fail=[&](std::string_view field,Word account=0,Word venue=0,Word instrument=0,Word order=0) {
    CounterComparison out{};
    out.first={origin.cut,proof.trading_day,0,account,venue,instrument,order,field};
    return out;
  };
  const auto unequal=[&](std::string_view field,auto evidence,auto replay,Word account,
                         Word venue=0,Word instrument=0,Word order=0) {
    auto out=fail(field,account,venue,instrument,order);
    out.first.evidence=std::to_string(evidence);
    out.first.replay=std::to_string(replay);
    return out;
  };
  if (proof.accounts.size()!=owner.accounts_.size()) return fail("funds.coverage");
  if (proof.positions.size()!=owner.instruments_.size()) return fail("position.coverage");
  if (proof.orders.size()>owner.lanes_.size()) return fail("order.coverage");
  std::vector<const AccountCut*> accounts(proof.accounts.size());
  for (const auto& account:proof.accounts) {
    const auto& terms=account.terms;
    const auto index=owner.accounts_.find({terms.account});
    if (!index || accounts[*index] || terms.group!=origin.cut.scope || !terms.currency.valid())
      return fail("funds.identity");
    accounts[*index]=&account;
  }
  // Reject an ambiguous account or a wrong currency anywhere in the cut
  // before comparing amounts, even on an earlier account.
  for (const auto& route:owner.history_->config.partitions) {
    const auto id=route.scope.account_id;
    const auto index=owner.accounts_.find({id});
    if (!index || !accounts[*index]) return fail("funds.identity");
    if (route.reference.currency!=accounts[*index]->terms.currency) return fail("funds.currency",id);
  }
  for (const auto& account:proof.accounts) {
    const auto& terms=account.terms;
    const auto index=owner.accounts_.find({terms.account});
    if (!index) return fail("funds.identity");
    const auto cash=projected_cash(terms,origin.cut.attempted,d.filled[*index],owner.reserved_[*index]);
    if (!cash) return fail("funds.unavailable",terms.account);
    if (*cash!=account.cash) {
      for (const auto& [key,member]:std::initializer_list<std::pair<std::string_view,Word Cash::*>>{
          {"funds.cut",&Cash::archive_ordinal},{"funds.filled",&Cash::filled_lots},
          {"funds.working",&Cash::working_lots},{"funds.balance",&Cash::balance},
          {"funds.available",&Cash::available},{"funds.used_margin",&Cash::used_margin},
          {"funds.frozen_margin",&Cash::frozen_margin},{"funds.fee",&Cash::commission},
          {"funds.frozen_fees",&Cash::frozen_commission}})
        if (account.cash.*member!=(*cash).*member)
          return unequal(key,account.cash.*member,(*cash).*member,terms.account);
      return fail("funds.cash",terms.account);
    }
  }
  for (const auto& route:owner.history_->config.partitions) {
    const auto id=route.scope.account_id;
    const auto index=owner.accounts_.find({id});
    if (!index || !accounts[*index] || owner.reserved_[*index]>route.limit) return fail("risk.scope",id);
    const auto available=route.limit-owner.reserved_[*index];
    if (accounts[*index]->available_lots!=available)
      return unequal("risk.available_lots",accounts[*index]->available_lots,available,id);
  }
  std::vector<bool> instruments(proof.positions.size()),orders(owner.lanes_.size());
  for (const auto& position:proof.positions) {
    const auto index=owner.instruments_.find({position.account,position.venue,position.instrument});
    if (!index || instruments[*index]) return fail("position.identity");
    if (owner.positions_[*index]!=position.lots)
      return unequal("position.lots",position.lots,owner.positions_[*index],
                     position.account,position.venue,position.instrument);
    instruments[*index]=true;
  }
  Word issued=0;
  for (Word root=0;root<owner.strategies_;++root) issued+=owner.lanes_[root]->opened;
  if (proof.orders.size()!=issued) return fail("order.coverage");
  for (const auto& item:proof.orders) {
    const auto lane=owner.find_order(item.order);
    if (!lane || orders[*lane]) return fail("order.identity");
    const auto& partition=*owner.lanes_[*lane];
    const auto& scope=partition.cfg.scope;
    if (scope.account_id!=item.account || scope.venue_id!=item.venue ||
        scope.instrument_id!=item.instrument)
      return fail("order.scope",scope.account_id,scope.venue_id,scope.instrument_id,item.order);
    const auto mismatch=[&](std::string_view field,auto left,auto right) {
      return unequal(field,left,right,item.account,item.venue,item.instrument,item.order);
    };
    if (partition.reservation!=item.reservation)
      return mismatch("order.reservation",item.reservation,partition.reservation);
    if (partition.plan.intent_id!=item.intent)
      return mismatch("order.intent",item.intent,partition.plan.intent_id);
    const auto balance=owner.balance(*lane);
    if (!balance) return fail("order.unavailable",item.account,item.venue,item.instrument,item.order);
    if (*balance!=item.balance) {
      const auto& a=item.balance;
      const auto& b=*balance;
      if (a.internal!=b.internal) return mismatch("order.internal",a.internal,b.internal);
      if (a.external!=b.external) return mismatch("order.external",a.external,b.external);
      if (a.reserved!=b.reserved) return mismatch("order.reserved",a.reserved,b.reserved);
      if (a.notional_ticks!=b.notional_ticks) return mismatch("order.notional_ticks",a.notional_ticks,b.notional_ticks);
      if (a.cancel_id!=b.cancel_id) return mismatch("order.cancel_id",a.cancel_id,b.cancel_id);
      if (a.position!=b.position) return mismatch("order.position",a.position,b.position);
      if (a.sent!=b.sent) return mismatch("order.sent",a.sent,b.sent);
      if (a.accepted!=b.accepted) return mismatch("order.accepted",a.accepted,b.accepted);
      if (a.cancelled!=b.cancelled) return mismatch("order.cancelled",a.cancelled,b.cancelled);
      if (a.rejected!=b.rejected) return mismatch("order.rejected",a.rejected,b.rejected);
      if (a.revoked!=b.revoked) return mismatch("order.revoked",a.revoked,b.revoked);
      if (a.withdrawn!=b.withdrawn) return mismatch("order.withdrawn",a.withdrawn,b.withdrawn);
      return fail("order.balance",item.account,item.venue,item.instrument,item.order);
    }
    orders[*lane]=true;
  }
  auto result=owner.compare_counter_image(proof.receivers);
  if (!result.complete) {
    if (!result.first) return fail("receiver.unverified");
    result.first.source=origin.cut;
    result.first.day=proof.trading_day;
  }
  return result;
} catch (const std::bad_alloc&) { return {}; }

std::vector<FencedCounterV1::Channel> Group::reauthorize(
    const Replay& replay,const Authorization& grant) {
  // Only daily recovery checks independent replies for every amendment.
  if (!on_owner() || amendment_requests_.size()) return {};
  return activate_reconciled(replay,grant,false);
}

std::vector<FencedCounterV1::Channel> Group::activate_reconciled(
    const Replay& replay,const Authorization& grant,bool working) try {
  if (runtime::HotPathIoScopeV1::active() || !on_owner() || !reservation_ ||
      !recovered_ || reports_only_ || stopped_ || closed_ || isolated_ || (!working && active_count()) ||
      amendment_requests_.size()!=amendment_answers_.size() ||
      !grant.now_ns || grant.now_ns<now_ || !replay.complete() ||
      !replay.reconcile(grant.proof).complete) return {};
  // Compare to the independently advanced cursor, including internal
  // decisions that never reached a receiver. A warm checkpoint's source
  // is the retained candidate itself and cannot act as this witness.
  const auto& source=*replay.domain_->owner->history_;
  if (source.config!=history_->config || source.rows.size()!=history_->rows.size() ||
      (!working && std::ranges::any_of(reserved_,[](Word n){ return n!=0; }))) return {};
  for (Word i=0;i<source.rows.size();++i)
    if (source.rows[i]!=history_->rows[i]) return {};
  auto channels=FencedCounterV1::activate_group(grant.proof.receivers,grant.receivers,
                                                grant.term,grant.now_ns,working);
  if (!channels.empty()) {
    now_=takeover_barrier_=grant.now_ns;
    recovered_=false;
  }
  return channels;
} catch (const std::bad_alloc&) { return {}; }
  catch (const std::length_error&) { return {}; }

std::optional<std::vector<Group::Word>> Replay::execution_sequence() const try {
  if (runtime::HotPathIoScopeV1::active() || !complete() || difference()) return {};
  std::vector<Word> sequence;
  const auto& rows=domain_->source->rows;
  for (Word i=0;i<rows.size();++i) {
    const auto event=Group::Event::decode(rows[i].input);
    const bool pair=event.op==Op::Pair;
    if (!pair && !(event.op==Op::Report && event.fact.kind==MemoryRouteKindV1::Fill)) continue;
    if (!event.id || (pair && event.id==UINT64_MAX) ||
        (!sequence.empty() && sequence.back()>=event.id)) return {};
    sequence.push_back(event.id);
    if (pair) sequence.push_back(event.id+1);
  }
  return sequence;
} catch (const std::bad_alloc&) { return {}; }

std::optional<std::vector<settlement::SettlementExecutionLineV1>>
Replay::settlement_lines() const try {
  if (runtime::HotPathIoScopeV1::active() || !complete() || difference()) return {};
  const auto& d=*domain_;
  const auto& owner=*d.owner;
  const auto& config=owner.history_->config;
  using Line=settlement::SettlementExecutionLineV1;
  std::vector<Line> lines;
  std::map<execution::ExecutionTargetKeyV2,U> index;
  const auto append=[&](const std::optional<execution::TradeReportV1>& fill,U epoch) {
    if (!fill) return false;
    const auto& f=*fill;
    const execution::ExecutionTargetKeyV2 key{f.envelope.tenant_id,f.venue_id,
                                             f.venue_session_id,f.execution_id};
    if (!index.emplace(key,lines.size()).second) return false;
    lines.push_back({f,epoch,f.quantity_lots,f.price_ticks,{}});
    return true;
  };
  for (U i=0;i<d.source->rows.size();++i) {
    const auto row=d.source->rows[i];
    const auto op=Op(row.input[0]);
    if (op!=Op::Pair && op!=Op::Report && op!=Op::Correction) continue;
    const auto event=Group::Event::decode(row.input);
    if (op==Op::Correction) {
      const auto found=index.find(event.correction.target);
      if (found==index.end() ||
          !settlement::apply_settlement_correction_v1(lines[found->second],event.correction)) return {};
    } else if (op==Op::Pair) {
      const auto& pair=event.pair;
      const auto leg=[&](U lane,const InternalFillV1& f) {
        const auto& p=*owner.lanes_[lane];
        auto plan=p.plan;
        // The subsequent residual submit can have reduced the working plan.
        plan.lots=p.cfg.strategy.lots;
        plan.expected_venue_session_id=config.internal_session;
        return append(gateway_sim::simulated_fill_v1(plan,
            {plan.tenant_id,pair.producer,plan.instrument_id,pair.epoch},pair.sequence,
            f.event,f.execution,config.internal_session,pair.lots,pair.price),pair.epoch);
      };
      if (!leg(event.lane,pair.buy) || !leg(event.peer,pair.sell)) return {};
    } else if (event.fact.kind==MemoryRouteKindV1::Fill) {
      const auto& f=event.fact;
      const auto& s=owner.lanes_[event.lane]->cfg.scope;
      if (!append(gateway_sim::simulated_fill_v1(f.plan,
          {s.tenant_id,s.producer_id,s.partition_key,s.epoch},f.source_sequence,
          f.event_id,f.execution_id,s.venue_session_id,f.lots,f.price_ticks),s.epoch)) return {};
      if (!owner.amendments_.empty()) {
        const auto& final=owner.amendments_[event.lane].effective;
        if (final.request) {
          // An execution crossing a request still belongs to the version
          // in force at execution. Only the aggregate uses the final size.
          const auto at=owner.executions_.find({s.venue_id,s.venue_session_id,f.execution_id});
          if (!at || *at>=owner.fill_limits_.size() || *at>=owner.fills_.size() ||
              owner.fills_[*at].lane!=event.lane) return {};
          lines.back().fill_limit_ticks=owner.fill_limits_[*at];
          lines.back().final_order_lots=final.lots;
        }
      }
    }
  }
  // Reconcile the projected effective lines against each parent's final
  // economic state, including reversed fills whose effective price is absent.
  struct Total { U internal{},external{},notional{}; };
  std::vector<Total> totals(owner.lanes_.size());
  for (const auto& line:lines) {
    const auto lane=owner.find_order(line.original.order_id);
    if (!lane) return {};
    auto& total=totals[*lane];
    auto& lots=line.original.venue_session_id==config.internal_session ? total.internal : total.external;
    const auto price=line.effective_price_ticks.value_or(0);
    const U n=line.effective_lots;
    if (n>UINT64_MAX-lots || (n && (price<=0 || U(price)>(UINT64_MAX-total.notional)/n))) return {};
    lots+=n;
    total.notional+=n*U(price);
  }
  for (U i=0;i<totals.size();++i) {
    const auto& b=owner.lanes_[i]->view;
    const auto& t=totals[i];
    if (b.internal!=t.internal || b.external!=t.external || b.notional_ticks!=t.notional)
      return {};
  }
  return lines;
} catch (const std::bad_alloc&) { return {}; }

std::optional<Group::Word> Replay::turnover(Word ticks,const contracts::InstrumentV1& i,
                                             const contracts::CurrencyV1& currency) noexcept {
  if (!i.valid() || !currency.valid() || i.quote_currency_id!=currency.id) return {};
  if (!ticks) return 0;
  std::array factors{ticks,Word(i.price_tick.coefficient),Word(i.lot_size.coefficient),
                     Word(i.contract_multiplier.coefficient)};
  const int scale=i.price_tick.scale+i.lot_size.scale+i.contract_multiplier.scale-currency.minor_units;
  // Cancel decimal denominators before multiplying, even across factors.
  for (int n=0;n<scale;++n) {
    Word divisor=10;
    for (auto& factor:factors) {
      const auto common=std::gcd(divisor,factor);
      factor/=common;
      divisor/=common;
    }
    if (divisor!=1) return {};
  }
  Word result=1;
  for (auto factor:factors) {
    if (result>UINT64_MAX/factor) return {};
    result*=factor;
  }
  for (int n=scale;n<0;++n) {
    if (result>UINT64_MAX/10) return {};
    result*=10;
  }
  return result;
}

Group::Word Replay::projection_scratch() const noexcept {
  // Reconciliation uses a pending count, order bitmap and lane totals
  // even when most slots have never been issued.
  if (!domain_->owner->on_owner()) return UINT64_MAX;
  const auto n=domain_->owner->lanes_.size();
  return n>UINT64_MAX/64 ? UINT64_MAX : n*64;
}

std::unique_ptr<const Replay::Projection> Replay::project(Word consumer,
    const std::filesystem::path& local,const Reconciliation& proof,
    std::span<FencedCounterV1* const> receivers) const try {
  auto cut=ordered_handoff(consumer,2,local,proof,receivers,HandoffOrder::Identity);
  if (!cut) return {};
  auto result=std::make_unique<Projection>();
  const auto notices=domain_->owner->amendment_answers_.size();
  if (notices) {
    result->amendments.reserve(notices);
    for (Word i=0;i<domain_->source->rows.size();++i) {
      const auto row=domain_->source->rows[i];
      const auto op=Op(row.input[0]);
      if (op!=Op::AmendAccepted && op!=Op::AmendRejected) continue;
      const auto e=Group::Event::decode(row.input);
      result->amendments.push_back({domain_->owner->lanes_[e.lane]->order,
                                    e.amendment,e.peer,op==Op::AmendAccepted});
    }
    if (result->amendments.size()!=notices) return {};
  }
  result->ingress.reserve(proof.receivers.size());
  // Histories have immutable cuts. Sort indices, not the histories.
  std::vector<Word> indices(proof.receivers.size());
  std::iota(indices.begin(),indices.end(),Word{});
  std::ranges::sort(indices,{},[&](Word index) {
    return receiver_identity(proof.receivers[index].cut.scope);
  });
  for (auto i:indices) result->ingress.push_back(proof.receivers[i]);
  const auto& owner=*domain_->owner;
  struct Totals { const AccountCut* account{}; Word filled{},working{},gross{}; };
  std::vector<Totals> totals(cut->accounts.size());
  for (const auto& a:cut->accounts) totals[*owner.accounts_.find({a.terms.account})].account=&a;
  result->amounts.reserve(cut->orders.size());
  for (const auto& o:cut->orders) {
    const auto lane=owner.find_order(o.order);
    if (!lane) return {};
    const auto& reference=owner.lanes_[*lane]->cfg.reference;
    const auto gross=turnover(o.balance.notional_ticks,reference.instrument,reference.currency);
    auto& t=totals[*owner.accounts_.find({o.account})];
    const auto& a=*t.account;
    if (!gross || *gross>UINT64_MAX-t.gross || o.balance.internal>UINT64_MAX-o.balance.external)
      return {};
    const auto filled=o.balance.internal+o.balance.external;
    const auto working=o.balance.reserved;
    if (filled>a.cash.filled_lots-t.filled || working>a.cash.working_lots-t.working) return {};
    t.filled+=filled;
    t.working+=working;
    t.gross+=*gross;
    // Account reconciliation already bounded aggregate products by funding.
    const auto& f=a.terms;
    result->amounts.push_back({o.order,o.account,f.currency.id,*gross,filled*f.fee_per_lot,
        filled*f.margin_per_lot,working*f.margin_per_lot,working*f.fee_per_lot});
  }
  for (const auto& t:totals)
    if (t.filled!=t.account->cash.filled_lots || t.working!=t.account->cash.working_lots) return {};
  result->cut=std::move(cut);
  return result;
} catch (const std::bad_alloc&) { return {}; }
  catch (const std::length_error&) { return {}; }

std::unique_ptr<const Replay::JointHandoff> Replay::handoff(
    Word consumer,Word version,const std::filesystem::path& local,
    const Reconciliation& proof,std::span<FencedCounterV1* const> receivers) const {
  return ordered_handoff(consumer,version,local,proof,receivers,HandoffOrder::Evidence);
}

std::unique_ptr<const Replay::JointHandoff> Replay::ordered_handoff(
    Word consumer,Word version,const std::filesystem::path& local,
    const Reconciliation& proof,std::span<FencedCounterV1* const> receivers,
    HandoffOrder order) const try {
  if (order!=HandoffOrder::Identity && order!=HandoffOrder::Evidence) return {};
  if (runtime::HotPathIoScopeV1::active() || !consumer || !version || local.empty() ||
      !complete() || receivers.empty() || receivers.size()!=proof.receivers.size()) return {};
  // A terminal fill does not resolve a request whose outcome is unknown.
  if (domain_->owner->amendment_requests_.size()!=domain_->owner->amendment_answers_.size())
    return {};
  const auto& archive=domain_->archive;
  // A caller may have kept the image open across a change in the live cut.
  // Recheck the actual local file and the original revoked endpoints on
  // both sides of projection. Only the local seal names this replica.
  const auto stable=[&] {
    for (Word i=0;i<receivers.size();++i)
      if (!receivers[i] || receivers[i]->cut()!=proof.receivers[i].cut) return false;
    runtime::VerifiedFileCutOptionsV1 options{};
    const auto& f=archive.file;
    options.expected_identity_and_size=std::array{f.device,f.inode,f.file_size};
    return runtime::verified_file_cut_v1(local,options)==f;
  };
  const auto compared=reconcile(proof);
  if (!compared.complete || !stable()) return {};
  auto lines=settlement_lines();
  if (!lines) return {};
  auto result=std::make_unique<JointHandoff>();
  result->consumer=consumer;
  result->projection_version=version;
  result->generation=proof.generation;
  result->trading_day=proof.trading_day;
  result->external_facts=compared.compared;
  result->origin=proof.origin;
  result->local=archive;
  result->accounts.assign(proof.accounts.begin(),proof.accounts.end());
  result->positions.assign(proof.positions.begin(),proof.positions.end());
  result->orders.assign(proof.orders.begin(),proof.orders.end());
  result->receivers.reserve(receivers.size());
  // Reconciliation has already checked uniqueness of these three keys.
  // Keep proof and live endpoints paired in their original order for stable().
  if (order==HandoffOrder::Identity) {
    std::ranges::sort(result->positions,{},[](const PositionCut& p) {
      return std::array{p.account,p.venue,p.instrument};
    });
    std::ranges::sort(result->orders,{},&OrderCut::order);
    // A receiver cut is immutable. Reorder references, never the cuts.
    std::vector<const FencedCounterV1::Cut*> cuts;
    cuts.reserve(receivers.size());
    for (const auto& receipt:proof.receivers) cuts.push_back(&receipt.cut);
    std::ranges::sort(cuts,{},[](const auto* cut) { return receiver_identity(cut->scope); });
    for (const auto* cut:cuts) result->receivers.push_back(*cut);
  } else {
    for (const auto& receipt:proof.receivers) result->receivers.push_back(receipt.cut);
  }
  result->lines=std::move(*lines);
  if (!stable()) return {};
  return result;
} catch (const std::bad_alloc&) { return {}; }
  catch (const std::length_error&) { return {}; }

runtime::ReplayDifferenceV1 Replay::difference() const {
  if (!domain_->owner->on_owner()) return {0,"thread"};
  return domain_->timeline->difference();
}
bool Replay::complete() const {
  return domain_->owner->on_owner() && domain_->timeline->complete();
}
} // namespace gtrader::execution_projection

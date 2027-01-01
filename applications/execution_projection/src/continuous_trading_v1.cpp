#include <chrono>
#include "memory_business_internal.hpp"
#include "counter_cash_v1.hpp"
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <algorithm>
#include <future>
#include <limits>

namespace gtrader::execution_projection {
using Session=ContinuousTradingV1;
using U=std::uint64_t;
using Step=BusinessStepV1;
using Group=MemoryBusinessGroupV1;
using Config=BusinessGroupConfigV1;

namespace {
// Match Group's fill warmup on cold construction. Reserving alone leaves
// the first write to each sequence page to the live report handler.
std::shared_ptr<std::vector<U>> prepare_sequence(const Config& c,U fills) {
  auto sequence=std::make_shared<std::vector<U>>();
  sequence->reserve(fills);
  sequence->resize(std::min(c.prefault_rows/3,fills));
  sequence->clear();
  return sequence;
}

bool valid(const Config& c,const Session::Permit& grant) {
  if (runtime::HotPathIoScopeV1::active() || c.partitions.empty() || !grant.term ||
      !grant.valid_from_ns || grant.scope!=c.group || !grant.day ||
      grant.day!=c.partitions.front().scope.trading_day || grant.day>UINT32_MAX) return false;
  return std::ranges::all_of(c.partitions,[&](const auto& p) {
    return contracts::TradingDayV1{p.reference.calendar.id,p.reference.calendar.revision,
                                   std::uint32_t(grant.day)}.valid();
  });
}
bool add(U& a,U b) {
  if (b>UINT64_MAX-a) return false;
  a+=b;
  return true;
}
bool move_position(std::int64_t& a,std::int64_t b) {
  if ((b>0 && a>INT64_MAX-b) || (b<0 && a<INT64_MIN-b)) return false;
  a+=b;
  return true;
}
}

std::optional<Config> Session::successor(const Config& base,U day) try {
  if (runtime::HotPathIoScopeV1::active() || base.partitions.empty() ||
      day<base.partitions.front().scope.trading_day || day>UINT32_MAX) return {};
  Config c=base;
  U order=0,hold=0,plan=0,extra=0,intent=0,session=c.internal_session;
  U epoch=0,feed=0;
  for (const auto& p:base.partitions) {
    epoch=std::max(epoch,p.scope.epoch);
    feed=std::max(feed,p.scope.feed_epoch);
    epoch=std::max(epoch,p.correction_epoch);
    const U n=p.order_capacity ? p.order_capacity : p.strategy.max_sequence;
    if (!n || !add(extra,n-1) || p.strategy.intent_id_base>UINT64_MAX-p.strategy.max_sequence)
      return {};
    order=std::max(order,p.order);
    hold=std::max(hold,p.reservation);
    plan=std::max(plan,p.plan);
    intent=std::max(intent,p.strategy.intent_id_base+p.strategy.max_sequence);
    session=std::max(session,p.scope.venue_session_id);
  }
  const U window=c.generation_orders ? c.generation_orders : c.active_slots;
  U total=extra;
  if (!window || !add(total,c.partitions.size()) || !add(c.group.generation,1+(total-1)/window) ||
      !add(order,extra) || !add(hold,extra) || !add(plan,extra) || !add(session,1)) return {};
  if (c.internal_session) {
    c.internal_session=session;
    if (!add(session,1) || !add(c.internal_epoch,1)) return {};
  }
  // Preserve distinct venue/session relationships and shared feeds.
  std::map<U,U> sessions,epochs,feeds,corrections;
  const auto renew=[](auto& table,U& maximum,U& key){
    auto [it,fresh]=table.try_emplace(key,0);
    if (fresh) {
      if (!add(maximum,1)) return false;
      it->second=maximum;
    }
    key=it->second;
    return true;
  };
  for (auto& p:c.partitions) {
    auto& s=p.scope;
    if (!add(order,1) || !add(plan,1) || !add(hold,1) ||
        !renew(epochs,epoch,s.epoch) || !renew(feeds,feed,s.feed_epoch) ||
        !renew(corrections,epoch,p.correction_epoch)) return {};
    const auto [entry,fresh]=sessions.try_emplace(s.venue_session_id,session);
    if (fresh && !add(session,1)) return {};
    s.venue_session_id=entry->second;
    p.order=order;
    p.plan=plan;
    p.reservation=hold;
    p.strategy.intent_id_base=intent;
    if (!add(intent,p.strategy.max_sequence)) return {};
    s.trading_day=day;
    p.strategy.source.epoch=s.feed_epoch;
  }
  return c;
} catch (...) { return {}; }

std::unique_ptr<Session> Session::start(Config c,Permit permit,Limits limits,
    std::span<const Replay::Funding> terms,const std::filesystem::path& path,
    runtime::JournalCommitIoV1 io) {
  return bootstrap(std::move(c),permit,limits,terms,path,io,nullptr,nullptr);
}

std::unique_ptr<Session> Session::bootstrap(Config c,Permit permit,Limits limits,
    std::span<const Replay::Funding> terms,const std::filesystem::path& path,
    runtime::JournalCommitIoV1 io,const std::filesystem::path* archive,
    const runtime::ReplaySealV1* seal,std::span<const Tariff> tariffs,
    std::span<const Tariff> closing,std::unique_ptr<Group> checked) try {
  business::Budget budget;
  if (!valid(c,permit) || limits.segments<2 || !limits.consumer ||
      !limits.history_days || limits.history_days>RollingAccountsV1::maximum_history ||
      !limits.max_open_layers || !budget.compute(c) || budget.bytes>limits.bytes ||
      budget.fills>(limits.bytes-budget.bytes)/sizeof(U)) return {};
  if (!limits.high_rows) {
    limits.high_rows=budget.events;
    if (!limits.resume_rows) limits.resume_rows=limits.high_rows/2;
  }
  if (limits.resume_rows>=limits.high_rows) return {};
  auto result=std::unique_ptr<Session>(new Session);
  result->limits_=limits;
  result->tracks_amendments_=c.amendment_capacity!=0;
  result->live_.reserve(limits.segments);
  result->draining_.reserve(limits.segments);
  result->revoked_.resize(c.partitions.size());
  const bool prebuilt=bool(checked);
  auto group=prebuilt ? std::move(checked) : std::unique_ptr<Group>(new Group(c));
  if (!group->claim_accounts()) return {};
  if (prebuilt) {
    if (!archive || !seal || !group->recovered_ || group->history_->config!=c) return {};
  } else if (archive) {
    if (!seal || !group->restore(*archive,*seal,nullptr)) return {};
    // Ordinary resume has no independent amendment replies. Reject before
    // starting a writer, even when a price change ended in a full fill.
    if (tariffs.empty() && group->amendment_requests_.size()) return {};
  } else if (!group->initialize()) return {};
  if (group->accounts_.size()!=terms.size()) return {};
  result->capital_.resize(terms.size());
  for (const auto& f:terms) {
    const auto index=group->accounts_.find({f.account});
    if (!index || f.group!=c.group || !f.opening_balance || !f.margin_per_lot ||
        f.opening_balance>INT64_MAX || result->capital_[*index].terms.account) return {};
    result->capital_[*index]={f,0,f.opening_balance};
  }
  result->positions_.resize(group->instruments_.size());
  for (const auto& p:c.partitions) {
    const auto& s=p.scope;
    if (p.reference.currency!=result->capital_[*group->accounts_.find({s.account_id})].terms.currency)
      return {};
    result->positions_[*group->instruments_.find({s.account_id,s.venue_id,s.instrument_id})]=
        {s.account_id,s.venue_id,s.instrument_id,0};
  }
  result->book_=std::make_shared<RollingAccountsV1>(limits.max_open_layers,limits.history_days);
  result->live_.push_back({std::move(group),permit,prepare_sequence(c,budget.fills)});
  if (result->live_.back().sequence->capacity()>(limits.bytes-budget.bytes)/sizeof(U)) return {};
  result->bytes_=budget.bytes+result->live_.back().sequence->capacity()*sizeof(U);
  auto& initial=result->live_.back();
  if (!tariffs.empty()) {
    auto& rates=initial.daily.emplace();
    DailySegment prior;
    if (!closing.empty() &&
        !bind_daily(prior,*initial.group,closing,permit.day,nullptr,0)) return {};
    if (!bind_daily(rates,*initial.group,tariffs,permit.day,
                    closing.empty()?nullptr:&prior,permit.day) ||
        rates.bytes()>limits.bytes-result->bytes_) return {};
    for (U i=0;i<result->capital_.size();++i) {
      const auto& f=result->capital_[i].terms;
      if (rates.accounts[i].margin!=f.margin_per_lot || rates.accounts[i].fee!=f.fee_per_lot)
        return {};
    }
    result->bytes_+=rates.bytes();
  }
  // Daily restart validates the entire candidate before starting any writer.
  if (archive && !tariffs.empty()) return result;
  // No partial archive for an invalid funding schedule or missing tariff.
  if (!initial.group->start_writer(path,io)) return {};
  return result;
} catch (...) { return {}; }

std::unique_ptr<Session::Prepared> Session::prepare(Config c,Permit permit,
    const std::filesystem::path& path,runtime::JournalCommitIoV1 io) try {
  business::Budget budget;
  if (!valid(c,permit) || !budget.compute(c)) return {};
  auto next=std::make_unique<Prepared>();
  next->permit=permit;
  next->sequence=prepare_sequence(c,budget.fills);
  next->group.reset(new Group(std::move(c)));
  if (!next->group->initialize() || !next->group->start_writer(path,io)) return {};
  return next;
} catch (...) { return {}; }

std::unique_ptr<Session> Session::start_daily(Config c,Permit permit,Limits limits,
    const Replay::Funding& funding,const Tariff& tariff,const std::filesystem::path& path) {
  return start_daily(std::move(c),permit,limits,{&funding,1},{&tariff,1},path);
}

std::unique_ptr<Session> Session::start_daily(Config c,Permit permit,Limits limits,
    std::span<const Replay::Funding> funding,std::span<const Tariff> tariffs,
    const std::filesystem::path& path,runtime::JournalCommitIoV1 io) {
  if (tariffs.empty()) return {};
  return bootstrap(std::move(c),permit,limits,funding,path,io,nullptr,nullptr,tariffs);
}

bool Session::bind_daily(DailySegment& rates,const Group& g,std::span<const Tariff> tariffs,
                         U day,const DailySegment* prior,U prior_day) {
  if (tariffs.empty() || tariffs.size()!=g.instruments_.size() ||
      (prior && (prior->instruments.size()!=tariffs.size() ||
                 prior->accounts.size()!=g.accounts_.size()))) return false;
  rates.instruments.resize(tariffs.size());
  rates.accounts.resize(g.accounts_.size());
  const auto& c=g.history_->config;
  for (const auto& t:tariffs) {
    if (!t.valid() || t.day!=tariffs.front().day || (!t.venue && tariffs.size()!=1)) return false;
    const auto& one=c.partitions.front().scope;
    const auto index=g.instruments_.find({t.account,t.venue?t.venue:one.venue_id,
                                          t.venue?t.instrument:one.instrument_id});
    if (!index || rates.instruments[*index].tariff.account) return false;
    if (prior) {
      const auto& old=prior->instruments[*index].tariff;
      // The post-cutoff tail already belongs to tomorrow's economic date.
      // Advancing the venue must preserve that exact approved tariff.
      if (old.key()!=t.key() || t.day<day || t.day<old.day ||
          (t.day==old.day && (day!=t.day ||
              (t!=old && (prior_day!=day || t.version<=old.version)))) ||
          (t.day>old.day && (day!=old.day || prior_day!=old.day || t.version==old.version)))
        return false;
    } else if (t.day!=day) return false;
    rates.instruments[*index].tariff=t;
    auto& a=rates.accounts[*g.accounts_.find({t.account})];
    a.margin=std::max(a.margin,t.risk_margin);
    a.fee=std::max(a.fee,t.reserve_fee());
    if (a.margin>INT64_MAX-a.fee) return false;
  }
  return true;
}

bool Session::DailySegment::adjust(U account,U instrument,U old_filled,U old_held,U filled,U held,
                                   std::int64_t net,bool corrected) {
  auto& item=instruments[instrument];
  if (old_filled!=filled) {
    item.reordered|=corrected;
    item.low=std::min(item.low,net);
    item.high=std::max(item.high,net);
  }
  auto& risk=accounts[account].risk;
  const auto& t=item.tariff;
  auto change=[](U& amount,U old,U now,U unit=1) {
    if (!unit || old==now) return true;
    if (old>amount/unit) return false;
    amount-=old*unit;
    return now<=UINT64_MAX/unit && add(amount,now*unit);
  };
  return change(item.gross,old_filled,filled) && change(item.held,old_held,held) &&
      change(risk.held,old_held,held) && change(risk.filled,old_filled,filled) &&
      change(risk.commission,old_filled,filled,t.reserve_fee()) &&
      change(risk.used_margin,old_filled,filled,t.risk_margin) &&
      change(risk.frozen_margin,old_held,held,t.risk_margin) &&
      change(risk.frozen_fees,old_held,held,t.reserve_fee());
}

bool Session::arm(Prepared& prepared,const Tariff* tariff) {
  return arm(prepared,std::span<const Tariff>{tariff,tariff?1U:0U});
}

bool Session::arm(Prepared& prepared,std::span<const Tariff> tariffs) try {
  if (runtime::HotPathIoScopeV1::active() || !active().on_owner() || !prepared.group ||
      !prepared.group->in_process() || next_.group) return false;
  collect();
  if (live_.size()+draining_.size()>=limits_.segments ||
      prepared.group->planned_bytes_>limits_.bytes-bytes_ ||
      prepared.sequence->capacity()>(limits_.bytes-bytes_-prepared.group->planned_bytes_)/sizeof(U) ||
      prepared.permit.term<=last_term_ || prepared.permit.term<=live_.back().permit.term || prepared.permit.valid_from_ns<=now_ ||
      prepared.permit.valid_from_ns<=live_.back().permit.valid_from_ns) return false;
  auto expected=successor(active().history_->config,prepared.permit.day);
  const auto& candidate=prepared.group->history_->config;
  if (!expected || candidate.partitions.size()!=expected->partitions.size()) return false;
  const auto& current=live_.back().daily;
  if (current.has_value()==tariffs.empty()) return false;
  std::optional<DailySegment> rates;
  U extra=0;
  if (current) {
    if (!bind_daily(rates.emplace(),*prepared.group,tariffs,prepared.permit.day,
                    &*current,live_.back().permit.day)) return false;
    extra=rates->bytes();
    if (extra>limits_.bytes-bytes_-prepared.group->planned_bytes_-
              prepared.sequence->capacity()*sizeof(U)) return false;
    // A version change may update a threshold priced at its prior tariff.
    // Preserve independent strategy thresholds and unrelated references.
    for (U i=0;i<expected->partitions.size();++i) {
      const auto index=prepared.group->lanes_[i]->instrument;
      const auto& t=rates->instruments[index].tariff;
      const auto& old=current->instruments[index].tariff;
      auto& p=expected->partitions[i];
      if (p.strategy.threshold_ticks!=candidate.partitions[i].strategy.threshold_ticks &&
          p.strategy.threshold_ticks==std::int64_t(old.fill_ticks))
        p.strategy.threshold_ticks=std::int64_t(t.fill_ticks);
      if (expected->price.price_ticks!=candidate.price.price_ticks &&
          p.scope.venue_id==expected->price.venue_id &&
          p.scope.instrument_id==expected->price.instrument_id &&
          expected->price.price_ticks==std::int64_t(old.fill_ticks))
        expected->price.price_ticks=std::int64_t(t.fill_ticks);
    }
  }
  for (U i=0;i<candidate.partitions.size();++i) {
    auto& approval=expected->partitions[i].promotion;
    if (!approval) continue;
    const auto& renewed=candidate.partitions[i].promotion;
    if (!renewed || renewed->manifest.generation<=approval->manifest.generation ||
        renewed->approval_digest==approval->approval_digest) return false;
    approval=renewed;
  }
  if (*expected!=candidate) return false;
  next_={std::move(prepared.group),prepared.permit,std::move(prepared.sequence)};
  next_.daily=std::move(rates);
  next_.group->owner_=std::this_thread::get_id();
  // Prepared is private, has never processed a turn and holds no grant.
  for (const auto& lane:next_.group->lanes_) lane->oms.owner_=next_.group->owner_;
  last_term_=prepared.permit.term;
  bytes_+=extra+next_.group->planned_bytes_+next_.sequence->capacity()*sizeof(U);
  return true;
} catch (...) { return false; }

void Session::poll_drains() {
  if (!runtime::HotPathIoScopeV1::active() && active().on_owner()) collect();
}

void Session::collect() {
  using State=runtime::AsyncArchiveWorkerV1::State;
  std::erase_if(draining_,[this](const Drain& d){
    if (const auto& g=d.local) {
      const auto state=g->archive_progress().local.state;
      if (state!=State::Failed && state!=State::Drained) return false;
      if (const auto backup=g->replica_progress();backup &&
          backup->local.state!=State::Failed && backup->local.state!=State::Drained) return false;
    } else if (!d.background.expired()) return false;
    bytes_-=d.bytes;
    return true;
  });
}
void Session::drain(std::shared_ptr<Group>& group) {
  (void)group->request_archive_stop();
  const U bytes=group->planned_bytes_;
  draining_.push_back({std::move(group),{},bytes});
}

bool Session::disarm(U now) {
  if (runtime::HotPathIoScopeV1::active() || !tick(now) || !next_.group ||
      now>=next_.permit.valid_from_ns) return false;
  bytes_-=next_.sequence->capacity()*sizeof(U)+(next_.daily?next_.daily->bytes():0);
  drain(next_.group);
  next_={};
  return true;
}

bool Session::tick(U now) {
  if (!active().on_owner() || !now || now<now_) return false;
  now_=now;
  return true;
}

bool Session::safe() const {
  return !isolated_ && std::ranges::none_of(live_,[](const auto& s){return s.group->isolated_.load();});
}

bool Session::advance(U now) {
  if (!tick(now) || !safe() || !next_.group || now<next_.permit.valid_from_ns) return false;
  auto& previous=*live_.back().group;
  // Give an idle segment an auditable final record, without revoking the successor.
  // A nonzero id names the successor. Ordinary session revocations have id zero.
  if (previous.history_->rows.empty() &&
      previous.turn({business::Op::Revoke,0,now,0,next_.permit.scope.generation})!=Step::Revoked)
    return false;
  // Both groups were constructed ahead of time. No registry release, heap
  // operation, thread creation, join or I/O at the boundary.
  next_.group->reservation_=std::move(previous.reservation_);
  live_.push_back(std::move(next_));
  return true;
}

Group* Session::find(U segment) const {
  if (!active().on_owner()) return nullptr;
  for (const auto& s:live_) if (s.permit.scope.generation==segment) return s.group.get();
  return nullptr;
}

U Session::published(U segment) const noexcept {
  const auto* g=find(segment);
  return g ? g->writer_->pins.size()+g->history_->rows.size() : 0;
}

Step Session::record(Step result) {
  if (result==Step::Isolated) isolated_=true;
  if (result==Step::Refused && denials_<UINT64_MAX) ++denials_;
  return result;
}

// The owner already checked scope and binding. Admission only needs the
// shared slot budget, without inspecting archive and retention telemetry.
std::optional<U> Session::free_slots(U limit) const {
  for (const auto& s:live_) {
    const auto used=s.group->active_count();
    if (used>limit) return {};
    limit-=used;
  }
  return limit;
}

std::optional<Session::Status> Session::status(U binding) const {
  const auto& g=active();
  const auto cap=g.capacity(binding);
  if (!cap) return {};
  const auto available=free_slots(cap->slot_limit);
  if (!available) return {};
  return Status{live_.back().permit.day,g.history_->config.group.generation,
      live_.back().permit.term,live_.size(),cap->slot_limit-*available,*available,bytes_,
      cap->order_limit-cap->issued,cap->quote_limit-cap->observed,cap->row_limit-cap->published_rows,
      live_.front().permit.scope.generation,denials_,bool(next_.group),!safe()};
}

std::optional<Session::Exposure> Session::exposure(U account) const {
  if (!active().on_owner()) return {};
  const auto index=active().accounts_.find({account});
  return index ? exposure_at(*index) : std::nullopt;
}

std::optional<Session::Exposure> Session::daily_exposure(U index,U skip,U filled,U base) const {
  // Bounded by the configured number of live segments. Never apply
  // today's fee or margin retroactively to an older reservation or fill.
  Exposure x{};
  for (U n=skip;n<live_.size();++n) {
    const auto& s=live_[n];
    if (!s.daily) return {};
    const auto& r=s.daily->accounts[index].risk;
    if (r.held!=s.group->reserved_[index] || !add(x.held,r.held) || !add(x.filled,r.filled) ||
        !add(x.commission,r.commission) || !add(x.used_margin,r.used_margin) ||
        !add(x.frozen_margin,r.frozen_margin) || !add(x.frozen_fees,r.frozen_fees)) return {};
  }
  if (x.filled!=filled) return {};
  x.available=base;
  for (auto cost:{x.commission,x.used_margin,x.frozen_margin,x.frozen_fees})
    x.available-=std::min(x.available,cost); // a settlement loss may exhaust new credit
  return x;
}

std::optional<Session::Exposure> Session::exposure_at(U index) const {
  if (index>=capital_.size()) return {};
  const auto& a=capital_[index];
  if (live_.back().daily) return daily_exposure(index,0,a.filled,a.base_available);
  U held=0;
  for (const auto& s:live_) if (!add(held,s.group->reserved_[index])) return {};
  const auto cash=detail::counter_cash({a.base_available,a.terms.margin_per_lot,a.terms.fee_per_lot},
      a.filled,held,detail::PendingFees::ReserveWorking);
  if (!cash) return {};
  return Exposure{held,a.filled,cash->commission,cash->used,cash->frozen,
                  cash->frozen_commission,cash->available};
}

std::optional<std::int64_t> Session::position(U a,U venue,U instrument) const {
  if (!active().on_owner()) return {};
  const auto index=active().instruments_.find({a,venue,instrument});
  if (!index) return {};
  auto value=positions_[*index].carried;
  for (const auto& s:live_) if (!move_position(value,s.group->positions_[*index])) return {};
  return value;
}

Step Session::quote(U binding,const strategy_sim::NormalizedTopOfBookV1& q,U evaluated,
                    U now,Handle& out,const strategy_sim::CommonQuoteSignalEvidenceV1* proof,bool observe_only) {
  out={};
  if (!tick(now)) return Step::Refused;
  if (!safe()) return Step::Isolated;
  if (binding>=revoked_.size() || revoked_[binding]) return record(Step::Refused);
  if (next_.group && now>=next_.permit.valid_from_ns && !advance(now)) return record(Step::Refused);
  auto& s=live_.back();
  const auto& p=s.group->history_->config.partitions[binding];
  const auto available=free_slots(s.group->slot_capacity());
  const auto account=s.group->lanes_[binding]->account;
  const auto cash=exposure_at(account);
  if (!available || q.exchange_time_ns<s.permit.valid_from_ns ||
      q.receive_time_ns<=s.permit.valid_from_ns) return record(Step::Refused);
  const auto& terms=capital_[account].terms;
  const auto* rate=s.daily ? &s.daily->instruments[s.group->lanes_[binding]->instrument].tariff : nullptr;
  const auto margin=rate?rate->risk_margin:terms.margin_per_lot;
  const auto fee=rate?rate->reserve_fee():terms.fee_per_lot;
  // The independent gross-only proof has a conservative per-account ceiling.
  // Check the whole requested quantity, including for multi-lot strategies.
  bool full=false;
  if (s.daily) {
    const auto& a=s.daily->accounts[account];
    const auto capacity=terms.opening_balance/(a.margin+a.fee);
    full=a.risk.filled>capacity || a.risk.held>capacity-a.risk.filled ||
         p.strategy.lots>capacity-a.risk.filled-a.risk.held;
  }
  const bool observe=observe_only || full || protect() || !cash || !*available || cash->held>p.limit ||
      p.strategy.lots>p.limit-cash->held ||
      !detail::counter_cash({cash->available,margin,fee},
                            0,p.strategy.lots,detail::PendingFees::ReserveWorking);
  const auto step=s.group->evaluate_quote(binding,q,evaluated,now,proof,observe);
  if (observe && step==Step::Observed && denials_<UINT64_MAX) ++denials_;
  if (step==Step::Reserved) {
    auto& root=*s.group->lanes_[binding];
    const auto lane=s.group->order_lane(binding,root.opened-1);
    if (!lane) return record(Step::Isolated);
    const auto& reserved=*s.group->lanes_[*lane];
    if (s.daily && !s.daily->adjust(account,reserved.instrument,0,0,0,reserved.prior_reserved))
      return record(Step::Isolated);
    out={s.permit.scope.generation,reserved.order};
  }
  return record(step);
}

Step Session::submit(Handle h,U now,Fact& out) {
  out={};
  if (!tick(now)) return Step::Refused;
  if (next_.group && now>=next_.permit.valid_from_ns && !advance(now)) return record(Step::Refused);
  // tick checked ownership. Only the active permit after any rollover may
  // submit, even when a retained segment has the same order number.
  const auto& current=live_.back();
  if (!safe() || protect() || h.segment!=current.permit.scope.generation || now<current.permit.valid_from_ns)
    return record(Step::Refused);
  auto& g=*current.group;
  const auto lane=g.find_order(h.order);
  if (!lane || !exposure_at(g.lanes_[*lane]->account) || revoked_[g.lanes_[*lane]->root])
    return record(Step::Refused);
  return record(g.submit(*lane,now,out));
}

bool Session::authorize_amend(Handle h,const MemoryScopeV1& scope,U filled,U total,
                              std::int64_t limit,U now) {
  if (!tick(now) || !safe() || protect() || (next_.group && now>=next_.permit.valid_from_ns) ||
      now<live_.back().permit.valid_from_ns) return false;
  auto* g=find(h.segment);
  if (g!=&active() || g->recovered_ || g->reports_only_) return false;
  auto lane=g->find_order(h.order);
  if (!lane || !g->active_slot(*lane)) return false;
  const auto& p=*g->lanes_[*lane];
  const auto& v=p.view;
  return p.cfg.scope==scope && !revoked_[p.root] && exposure(scope.account_id) &&
      v.sent && v.accepted && !v.cancel_id && !v.rejected && !v.cancelled && !v.revoked &&
      v.external==filled && total>filled && total<=p.plan.lots &&
      contracts::within_positive_limit_v1(p.plan.side,p.plan.limit_price_ticks,limit);
}

Step Session::request_amend(Handle h,const MemoryScopeV1& scope,const Amendment& a,U filled,U now) {
  return request_amend_if(h,scope,a,filled,now,{});
}

Step Session::request_amend_if(Handle h,const MemoryScopeV1& scope,const Amendment& a,U filled,U now,
                               const Group::AmendCapture& capture) {
  if (!tracks_amendments_ || !authorize_amend(h,scope,filled,a.lots,a.limit_ticks,now))
    return Step::Refused;
  auto& g=*live_.back().group;
  Group::Event event{business::Op::Amend,*g.find_order(h.order),now,filled};
  event.amendment=a;
  return record(g.turn(event,nullptr,capture ? &capture : nullptr));
}

Step Session::resolve_amend(Handle h,const MemoryScopeV1& scope,const Amendment& a,U filled,
                            AmendOutcome outcome,U now) {
  if (!tracks_amendments_ || !tick(now) ||
      (outcome!=AmendOutcome::Accepted && outcome!=AmendOutcome::Rejected)) return Step::Refused;
  auto* g=find(h.segment);
  if (!g) return record(Step::Refused);
  const auto lane=g->find_order(h.order);
  if (!lane || g->lanes_[*lane]->cfg.scope!=scope) return record(Step::Refused);
  using Op=business::Op;
  Group::Event event{outcome==AmendOutcome::Accepted ? Op::AmendAccepted : Op::AmendRejected,
                     *lane,now,filled};
  event.amendment=a;
  return record(g->turn(event));
}

template<class Action>
Step Session::change(Handle h,U now,Action action) {
  if (!tick(now)) return Step::Refused;
  auto* g=find(h.segment);
  if (!g) return record(Step::Refused);
  const auto lane=g->find_order(h.order);
  if (!lane) return record(Step::Refused);
  const auto& p=*g->lanes_[*lane];
  const auto before=p.view.internal+p.view.external;
  const auto held=p.prior_reserved;
  const auto step=action(*g,*lane);
  auto& filled=capital_[p.account].filled;
  if (before>filled) return record(Step::Isolated);
  filled-=before;
  if (!add(filled,p.view.internal+p.view.external)) return record(Step::Isolated);
  if (live_.back().daily && (p.view.internal+p.view.external!=before || p.prior_reserved!=held)) {
    for (auto& s:live_) if (s.group.get()==g) {
      if (!s.daily || !s.daily->adjust(p.account,p.instrument,before,held,
                                       p.view.internal+p.view.external,p.prior_reserved,
                                       g->positions_[p.instrument],step==Step::Corrected))
        return record(Step::Isolated);
    }
  }
  if (step==Step::Reported && p.view.external+p.view.internal>before) {
    for (auto& s:live_) if (s.group.get()==g) {
      if (s.sequence->size()>=s.sequence->capacity() || sequence_==UINT64_MAX)
        return record(Step::Isolated);
      s.sequence->push_back(++sequence_);
    }
  }
  return record(step);
}

Step Session::confirm(Handle buy,Handle sell,const InternalPairV1& pair,U now) {
  if (!tick(now)) return Step::Refused;
  if (next_.group && now>=next_.permit.valid_from_ns && !advance(now)) return record(Step::Refused);
  auto& s=live_.back();
  if (!safe() || protect() || find(buy.segment)!=s.group.get() || buy.segment!=sell.segment)
    return record(Step::Refused);
  const auto a=s.group->find_order(buy.order),b=s.group->find_order(sell.order);
  if (!a || !b || !exposure(s.group->lanes_[*a]->cfg.scope.account_id) ||
      !exposure(s.group->lanes_[*b]->cfg.scope.account_id) || revoked_[s.group->lanes_[*a]->root] || revoked_[s.group->lanes_[*b]->root])
    return record(Step::Refused);
  if (sequence_>UINT64_MAX-2) return record(Step::Refused);
  // The existing canonical id field is unused on Pair and Report. Pin
  // economic order there, including ties in the business clock.
  Group::Event event{business::Op::Pair,*a,now,*b,sequence_+1};
  event.pair=pair;
  const auto result=s.group->turn(event);
  if (result==Step::Matched) {
    if (s.sequence->capacity()-s.sequence->size()<2 || sequence_>UINT64_MAX-2)
      return record(Step::Isolated);
    for (const auto lane:{*a,*b}) {
      s.sequence->push_back(++sequence_);
      const auto& l=*s.group->lanes_[lane];
      if (!add(capital_[l.account].filled,pair.lots) ||
          (s.daily && !s.daily->adjust(l.account,l.instrument,0,pair.lots,pair.lots,0,
                                       s.group->positions_[l.instrument])))
        return record(Step::Isolated);
    }
  }
  return record(result);
}

Step Session::withdraw(Handle h,U now) {
  return change(h,now,[&](Group& g,U lane){return g.withdraw(lane,now);});
}
Step Session::cancel(Handle h,U request,U now,Fact& out) {
  out={};
  return change(h,now,[&](Group& g,U lane){return g.cancel(lane,request,now,out);});
}
Step Session::protective_cancel(Handle h,U request,U now,Group::CancelAuthority authority,Fact& out) {
  out={};
  return change(h,now,[&](Group& g,U lane){return g.protective_cancel(lane,request,now,authority,out);});
}
Step Session::report(Handle h,const MemoryScopeV1& scope,const Fact& fact,U now) {
  return change(h,now,[&](Group& g,U lane) {
    if (g.lanes_[lane]->cfg.scope!=scope) return Step::Refused;
    Group::Event event{business::Op::Report,lane,now};
    event.fact=fact;
    if (fact.kind==MemoryRouteKindV1::Fill) {
      if (sequence_==UINT64_MAX) return Step::Isolated;
      event.id=sequence_+1;
    }
    return g.turn(event);
  });
}
Step Session::correct(Handle h,const execution::ExecutionCorrectionV2& correction,U now) {
  return change(h,now,[&](Group& g,U lane){return g.correct(lane,correction,now);});
}
Step Session::revoke(U binding,U now) {
  if (!tick(now) || binding>=revoked_.size()) return Step::Refused;
  revoked_[binding]=1;
  return record(live_.back().group->revoke(binding,now));
}

bool Session::seal_revoked_daily(U id) {
  if (runtime::HotPathIoScopeV1::active() || owner_!=std::this_thread::get_id() ||
      !active().on_owner() || !safe()) return false;
  for (U i=0;i+1<live_.size();++i) {
    const auto& segment=live_[i];
    if (segment.permit.scope.generation!=id) continue;
    auto& g=*segment.group;
    if (!segment.daily || g.reservation_ || g.active_count() ||
        g.amendment_requests_.size()!=g.amendment_answers_.size()) return false;
    // Do not close the standby path while the primary is behind. In that
    // case retirement retains its normal stop and verification obligations.
    // Only the owner installs attempts. No mutex, join or filesystem work
    // on this control turn. The ordinary retirement still stops both.
    const auto& writer=g.writer_->active;
    if (!writer) return false;
    const auto progress=writer->worker.progress();
    if (progress.state==runtime::AsyncArchiveWorkerV1::State::Failed ||
        progress.confirmed!=published(id)) return false;
    if (writer->early_seal) return true;
    g.stopped_=true;
    writer->early_seal=true;
    writer->worker.request_stop();
    if (const auto& replica=g.writer_->replica) replica->worker.request_stop();
    return true;
  }
  return false;
}

std::optional<Session::Source> Session::source(U segment) const {
  if (runtime::HotPathIoScopeV1::active() || !active().on_owner()) return {};
  for (const auto& s:live_) if (s.permit.scope.generation==segment) return Source{s.group};
  return {};
}
std::optional<runtime::ReplaySealV1> Session::Source::copy(
    const std::filesystem::path& path,runtime::JournalCommitIoV1 io) const {
  return group_->copy_prefix(path,io);
}
std::optional<runtime::ReplaySealV1> Session::Source::copy_through(
    const std::filesystem::path& path,U published_through,runtime::JournalCommitIoV1 io) const {
  return group_->copy_published(path,io,published_through);
}
Group::ArchiveProgress Session::Source::progress() const { return group_->archive_progress(); }
namespace {
bool matches_original_cut(const std::filesystem::path& path,const runtime::VerifiedFileCutV1& file) {
  const std::array identity{file.device,file.inode,file.file_size};
  return runtime::verified_file_cut_v1(path,{{},identity})==file;
}

std::unique_ptr<Group::Replay> open_budgeted(const Config& config,
    const std::filesystem::path& path,const runtime::ReplaySealV1& seal,
    const Group::Replay::BudgetPool& pool,U cap) {
  if (!cap) return Group::Replay::open(config,path,seal,&pool);
  auto cold=config;
  cold.memory_budget_bytes=config.memory_budget_bytes ? std::min(cap,config.memory_budget_bytes) : cap;
  return Group::Replay::open(cold,path,seal,&pool);
}
void publish_max(std::atomic<U>& cursor,U value) {
  auto prior=cursor.load();
  while (value>prior && !cursor.compare_exchange_weak(prior,value)) {}
}
}

std::unique_ptr<MemoryBusinessGroupV1::Replay> Session::Source::verify(
    const std::filesystem::path& path,const runtime::ReplaySealV1& seal,
    U expected,const Replay::BudgetPool& pool,U replay_bytes) const try {
  const auto& g=*group_;
  if (runtime::HotPathIoScopeV1::active() || !g.in_process() || g.on_owner() ||
      g.isolated_ || !expected || seal.cut.first_loss || seal.cut.attempted!=expected ||
      seal.cut.scope!=g.history_->config.group || expected!=progress().published) return {};
  auto replay=open_budgeted(g.history_->config,path,seal,pool,replay_bytes);
  if (!replay) return {};
  replay->advance(UINT64_MAX);
  const auto prefix=replay->verified_prefix();
  const auto& h=prefix.source_;
  if (!h || h->rows.size()+g.writer_->pins.size()!=expected) return {};
  // Pinned immutable blocks are readable through the acquired publication
  // cursor. Never inspect the concurrently changing owner-only rows.size().
  for (U i=0;i<h->rows.size();++i)
    if (h->rows[i]!=g.history_->rows[i]) return {};
  if (g.isolated_ || progress().published!=expected) return {};
  auto evidence=std::make_shared<Evidence>(path,seal);
  {
    std::lock_guard lock(g.writer_->monitoring);
    auto& previous=g.writer_->evidence;
    if (!previous || previous->seal.cut.attempted<=expected) previous=std::move(evidence);
  }
  return replay;
} catch (...) { return {}; }

std::optional<runtime::ReplaySealV1> Session::Source::transfer(
    const std::filesystem::path& spool,MemoryArchiveRelayV1& relay,
    runtime::AuthenticatedTcpReceiverV1& reply) const {
  const auto seal=copy(spool,relay.replica_io());
  if (!seal || !relay.finish(*seal)) return {};
  auto receipt=relay.receipt(reply);
  if (!receipt || group_->isolated_ || receipt->cut.scope!=seal->cut.scope ||
      receipt->cut.first_loss || receipt->cut.attempted!=seal->cut.attempted) return {};
  publish_max(group_->writer_->receiver_ack,receipt->cut.attempted);
  return receipt;
}

std::optional<Session::Window> Session::window(U id) const {
  if (runtime::HotPathIoScopeV1::active()) return {};
  const auto* group=find(id);
  if (!group) return {};
  const auto p=group->archive_progress();
  const auto proof=group->writer_->proof();
  const bool lost=proof && proof->lost.load();
  const U verified=proof && !lost ? proof->seal.cut.attempted : 0;
  const auto backup=group->replica_progress();
  const bool bad=backup && backup->local.state==runtime::AsyncArchiveWorkerV1::State::Failed;
  const U spare=backup && !bad ? backup->local.confirmed : 0;
  if (spare>p.published) return {};
  const auto ack=group->writer_->receiver_ack.load();
  if (!p.attempt || std::max({verified,ack,p.local.confirmed})>p.published) return {};
  const bool failed=p.local.state==runtime::AsyncArchiveWorkerV1::State::Failed;
  return Window{id,p.published,p.local.confirmed,verified,ack,
      p.published-(failed ? 0 : p.local.confirmed),p.published-verified,
      p.published-ack,p.attempt,failed,lost,bad,backup ? backup->attempt : 0,spare,
      p.in_flight,p.queued};
}

bool Session::Evidence::check() const noexcept try {
  if (runtime::HotPathIoScopeV1::active() || lost.load()) return false;
  runtime::VerifiedFileCutOptionsV1 options{};
  const auto& file=seal.file;
  options.expected_identity_and_size=std::array{file.device,file.inode,file.file_size};
  if (runtime::verified_file_cut_v1(path,options)!=file) lost.store(true);
  return !lost.load();
} catch (...) { lost.store(true); return false; }

std::vector<Session::Window> Session::windows() const {
  if (runtime::HotPathIoScopeV1::active() || !active().on_owner()) return {};
  std::vector<Window> result;
  for (const auto& s:live_) {
    const auto w=window(s.permit.scope.generation);
    if (!w) return {};
    result.push_back(*w);
  }
  return result;
}

std::vector<std::weak_ptr<const Session::Evidence>> Session::audits() const {
  std::vector<std::weak_ptr<const Evidence>> result;
  if (!runtime::HotPathIoScopeV1::active() && active().on_owner())
    for (const auto& s:live_)
      if (auto proof=s.group->writer_->proof()) result.emplace_back(proof);
  return result;
}

bool Session::standby(U segment,const std::filesystem::path& fresh) {
  auto* g=find(segment);
  return g && g->start_replica(fresh);
}

bool Session::attach_guard(const std::shared_ptr<std::atomic<bool>>& block) {
  if (!block || guard_ || !active().on_owner() || runtime::HotPathIoScopeV1::active()) return false;
  guard_=block;
  return true;
}

// No writer lock, disk polling or allocation on an order turn. Until the
// next sample all newly published rows cost a credit, even after an I/O ACK.
bool Session::admission_room(U need) const noexcept {
  if (!active().on_owner() || !need || protecting_ || (guard_ && guard_->load())) return false;
  for (const auto& s:live_) {
    const auto rows=s.group->history_->rows.size();
    if (s.sampled_rows>rows || !add(need,rows-s.sampled_rows)) return false;
  }
  return need<=limits_.high_rows;
}

bool Session::protect() {
  if (protecting_ || (guard_ && guard_->load(std::memory_order_acquire))) return true;
  U pending=0;
  for (const auto& s:live_) {
    const auto rows=s.group->history_->rows.size();
    if (s.sampled_rows>rows || !add(pending,rows-s.sampled_rows) ||
        pending>=limits_.high_rows) {
      protecting_=true;
      break;
    }
  }
  return protecting_;
}

std::optional<Session::Monitor> Session::sample(U binding,U warn,U ns) {
  if (!active().on_owner() || !ns || ns<=last_ns_) return {};
  auto m=monitor(binding,warn);
  if (!m) return {};
  // Capture a threshold crossed by the last published turn before
  // subtracting credits. Hysteresis applies even without another quote.
  protecting_=protecting_ || m->pending_business>=limits_.high_rows;
  U pending=0;
  for (auto& s:live_) {
    const auto& g=*s.group;
    const auto w=window(s.permit.scope.generation);
    if (!w) return {};
    const U pins=g.writer_->pins.size();
    const U trusted=std::max({w->failed ? U{} : w->primary_confirmed,w->verified_copy,
                              w->backup_confirmed});
    s.sampled_rows=trusted>pins ? trusted-pins : 0;
    if (!add(pending,g.history_->rows.size()-s.sampled_rows)) return {};
  }
  if (pending>=limits_.high_rows) protecting_=true;
  else if (pending<=limits_.resume_rows) protecting_=false;
  m->pending_business=pending;
  m->protecting=protecting_ || (guard_ && guard_->load());
  if (pending>=limits_.high_rows) m->estimated_ns_to_high=0;
  else if (last_ns_ && m->state.segment==last_active_ && last_oldest_==m->state.oldest &&
           pending>last_pending_) {
    const U headroom=limits_.high_rows-pending;
    const U elapsed=ns-last_ns_;
    if (headroom<=UINT64_MAX/elapsed)
      m->estimated_ns_to_high=headroom*elapsed/(pending-last_pending_);
  }
  last_ns_=ns;
  last_pending_=pending;
  last_active_=m->state.segment;
  last_oldest_=m->state.oldest;
  if (m->alarm==Alarm::Protecting) m->alarm=Alarm::Healthy;
  if (m->alarm==Alarm::Healthy || m->alarm==Alarm::Lagging) {
    if (m->protecting) m->alarm=Alarm::Protecting;
    else if (m->backlog>warn || (m->estimated_ns_to_high &&
             *m->estimated_ns_to_high<=limits_.lead_ns)) m->alarm=Alarm::Lagging;
  }
  return m;
}

std::optional<Session::Monitor> Session::monitor(U binding,U warn_rows) const {
  if (runtime::HotPathIoScopeV1::active()) return {};
  const auto snapshot=status(binding);
  if (!snapshot) return {};
  Monitor m{*snapshot,0,0,0,0,draining_.size(),
      limits_.segments-live_.size()-draining_.size()-bool(next_.group),
      limits_.bytes-bytes_,Alarm::Healthy};
  m.next_bytes=active().planned_bytes_+live_.back().sequence->capacity()*sizeof(U)+
      (live_.back().daily?live_.back().daily->bytes():0);
  m.fits_next=m.state.armed || (m.free_segments && m.free_bytes>=m.next_bytes);
  m.high_rows=limits_.high_rows;
  m.resume_rows=limits_.resume_rows;
  for (const auto& s:live_) {
    if (!add(m.pending_business,s.group->history_->rows.size()-s.sampled_rows)) return {};
    const auto p=s.group->archive_progress();
    if (!p.attempt || p.local.confirmed>p.published ||
        !add(m.published,p.published) || !add(m.confirmed,p.local.confirmed)) return {};
    m.in_flight+=p.in_flight;
    m.queued+=p.queued;
    if (p.local.state==runtime::AsyncArchiveWorkerV1::State::Failed) ++m.failed_writers;
  }
  m.backlog=m.published-m.confirmed;
  m.protecting=protecting_ || (guard_ && guard_->load()) || m.pending_business>=m.high_rows;
  if (m.state.isolated) m.alarm=Alarm::Isolated;
  else if (m.failed_writers) m.alarm=Alarm::Failed;
  else if (!m.state.available_slots || !m.state.remaining_orders ||
           !m.state.remaining_quotes || !m.state.remaining_rows) m.alarm=Alarm::Exhausted;
  else if (!m.fits_next) m.alarm=Alarm::Exhausted;
  else if (m.protecting) m.alarm=Alarm::Protecting;
  else if (m.backlog>warn_rows) m.alarm=Alarm::Lagging;
  return m;
}

std::shared_ptr<const Group::Replay::Projection> Session::inspect_after_loss(
    const Config& config,const std::filesystem::path& local,const runtime::ReplaySealV1& seal,
    const Replay::Reconciliation& proof,std::span<FencedCounterV1* const> receivers,
    MemorySettlementDeliveryV1::Latest latest,const Replay::BudgetPool& pool,
    U consumer,U payload_bytes,U replay_bytes) try {
  if (runtime::HotPathIoScopeV1::active() || !latest || seal.cut.first_loss ||
      seal.cut.scope!=config.group || seal.cut.attempted!=proof.origin.cut.attempted) return {};
  auto replay=open_budgeted(config,local,seal,pool,replay_bytes);
  if (!replay) return {};
  replay->advance(UINT64_MAX);
  // Reuse the same before/after tip, receiver and file checks as settlement.
  // The alias retains the budget reservations but exposes no posting method.
  std::shared_ptr<const MemorySettlementDeliveryV1> evidence=
      MemorySettlementDeliveryV1::prepare_current(*replay,consumer,local,proof,receivers,
                                                  std::move(latest),pool,payload_bytes);
  if (!evidence || !evidence->projection()) return {};
  return {evidence,evidence->projection()};
} catch (...) { return {}; }

std::unique_ptr<Session> Session::resume(const Config& config,
    const std::filesystem::path& local,const runtime::ReplaySealV1& seal,
    const Replay::Reconciliation& proof,std::span<FencedCounterV1* const> receivers,
    MemorySettlementDeliveryV1::Latest latest,const Replay::BudgetPool& pool,
    const Restart& restart,std::vector<FencedCounterV1::Channel>& channels) try {
  if (runtime::HotPathIoScopeV1::active() || !channels.empty() || !latest ||
      (seal.file.device==proof.origin.file.device && seal.file.inode==proof.origin.file.inode) ||
      restart.initial_scope!=config.group || restart.fresh.empty() || restart.fresh==local ||
      seal.cut.first_loss || seal.cut.scope!=config.group ||
      seal.cut.attempted!=proof.origin.cut.attempted) return {};
  auto replay=open_budgeted(config,local,seal,pool,0);
  if (!replay) return {};
  replay->advance(UINT64_MAX);
  // Recheck independence on every read, including the final callback
  // before activation. Matching bytes alone cannot certify a current tip.
  auto independent=[latest=std::move(latest),file=seal.file] {
    auto tip=latest();
    if (tip && tip->file.device==file.device && tip->file.inode==file.inode) tip.reset();
    return tip;
  };
  auto evidence=MemorySettlementDeliveryV1::prepare_current(*replay,restart.limits.consumer,
      local,proof,receivers,std::move(independent),pool,restart.payload_bytes);
  if (!evidence) return {};
  std::vector<Replay::Funding> terms;
  for (const auto& a:proof.accounts) terms.push_back(a.terms);
  const auto& grant=restart.grant;
  auto out=bootstrap(config,grant,restart.limits,terms,restart.fresh,{},&local,&seal);
  if (!out) return {};
  auto& seg=out->live_.back();
  auto& g=*seg.group;
  for (const auto& a:proof.accounts) {
    out->capital_[*g.accounts_.find({a.terms.account})].filled=a.cash.filled_lots;
    auto cash=out->exposure(a.terms.account);
    if (!cash || cash->available!=a.cash.available) return {};
  }
  for (U i=0;i<g.history_->rows.size();++i) {
    const auto e=Group::Event::decode(g.history_->rows[i].input);
    if (e.op==business::Op::Revoke) out->revoked_.at(e.lane)=1;
    const bool pair=e.op==business::Op::Pair;
    if (!pair && !(e.op==business::Op::Report && e.fact.kind==MemoryRouteKindV1::Fill)) continue;
    if (e.id!=out->sequence_+1 || seg.sequence->capacity()-seg.sequence->size()<1U+pair) return {};
    seg.sequence->push_back(++out->sequence_);
    if (pair) seg.sequence->push_back(++out->sequence_);
  }
  out->now_=grant.valid_from_ns;
  out->last_term_=grant.term;
  if (!evidence->current()) return {};
  auto next=g.reauthorize(*replay,{proof,receivers,grant.term,grant.valid_from_ns});
  if (next.empty()) return {};
  channels.swap(next);
  return out;
} catch (...) { return {}; }

// The independent order query is in proof order. Reconciliation has
// already matched the original immutable plans and conservative balances.
// Do not confuse the native leaves after a reduction with that cash hold.
bool Session::verify_daily_orders(const DailyArchive& a,std::span<const WorkingOrder> queries,
                                  U& pending) {
  auto& g=*live_.back().group;
  for (const auto& row:a.proof.orders) {
    const auto& b=row.balance;
    if (!b.reserved && !b.cancelled) continue;
    if (!b.sent || b.rejected || pending==queries.size()) return false;
    const auto& query=queries[pending++];
    if (query.handle!=Handle{a.config.group.generation,row.order} || query.cancel_id!=b.cancel_id)
      return false;
    const auto index=g.find_order(row.order);
    if (!index) return false;
    auto& lane=*g.lanes_[*index];
    const auto effective=g.amendments_.empty() ? Amendment{} : g.amendments_[*index].effective;
    U remaining=b.reserved;
    if (effective.request) {
      if (query.terms!=QueryTerms::Changed || query.request!=effective.request ||
          query.revision!=effective.revision+1 || query.total!=effective.lots ||
          query.limit_ticks!=effective.limit_ticks || b.external>effective.lots ||
          (lane.amended_full && b.external!=effective.lots) ||
          (b.cancel_id && !b.cancelled)) return false;
      remaining=effective.lots-b.external;
    } else if (query.terms!=QueryTerms::Original || query.request || query.revision ||
               query.total || query.limit_ticks) return false;
    if (b.cancelled) {
      if (!b.cancel_id || !query.cancel_event ||
          g.acknowledgements_.find({row.venue,lane.cfg.scope.venue_session_id,query.cancel_event})!=index ||
          query.final_through!=g.sources_[lane.reports_source].next()-1 || query.remaining)
        return false;
      // Never release the cash here. Only mark this privately checked
      // candidate final, preventing a conflicting new fill after takeover.
      lane.cancel_final=true;
    } else if (query.cancel_event || query.final_through || query.remaining!=remaining) return false;
  }
  return true;
}

// Reconstruct each unretired segment separately. The gross replay proof uses
// the account ceiling, whereas the live book charges the original instrument.
bool Session::restore_daily_risk(const DailyArchive& a,const Replay& replay,
                                 U successor_generation,std::vector<U>& ids) {
  auto& s=live_.back();
  auto& g=*s.group;
  auto& rates=*s.daily;
  // Every issued request needs a definitive independent reply, including
  // fully filled and cancelled orders no longer in the working set.
  if (!g.recovered_ || g.amendment_requests_.size()!=a.amendments.size() ||
      g.amendment_answers_.size()!=a.amendments.size()) return false;
  U notices=0;
  auto order=replay.execution_sequence();
  if (!order || order->size()>s.sequence->capacity()) return false;
  ids.insert(ids.end(),order->begin(),order->end());
  s.sequence->assign(order->begin(),order->end());
  for (U i=0;i<g.history_->rows.size();++i) {
    const auto e=Group::Event::decode(g.history_->rows[i].input);
    if (e.op==business::Op::AmendAccepted || e.op==business::Op::AmendRejected) {
      const auto outcome=e.op==business::Op::AmendAccepted ?
          AmendOutcome::Accepted : AmendOutcome::Rejected;
      if (notices>=a.amendments.size() ||
          a.amendments[notices++]!=DailyAmendment{{a.config.group.generation,g.lanes_[e.lane]->order},
                                                  e.amendment,e.peer,outcome}) return false;
    }
    if (e.op==business::Op::Revoke) {
      if (e.lane>=revoked_.size()) return false;
      if (e.id) {
        if (e.lane || e.peer || g.history_->rows.size()!=1 || e.id!=successor_generation)
          return false;
      } else {
        revoked_[e.lane]=1;
      }
    }
  }
  if (notices!=a.amendments.size()) return false;
  for (const auto& lane:g.lanes_) {
    const auto& p=*lane;
    U lots=p.view.internal;
    // Reconstruct the final gross position without assuming any particular
    // execution order for offset protection. Count all adverse fills.
    if (!add(lots,p.view.external) || (p.prior_reserved && !p.view.sent) ||
        ((lots || p.prior_reserved) && !rates.adjust(p.account,p.instrument,0,0,lots,p.prior_reserved,
                               g.positions_[p.instrument],true))) return false;
  }
  for (const auto& row:a.proof.accounts) {
    const auto i=g.accounts_.find({row.terms.account});
    if (!i) return false;
    auto& capital=capital_[*i];
    const auto& r=rates.accounts[*i];
    if (row.terms.currency!=capital.terms.currency ||
        row.terms.opening_balance!=capital.terms.opening_balance ||
        row.terms.margin_per_lot!=r.margin || row.terms.fee_per_lot!=r.fee ||
        row.cash.working_lots!=r.risk.held || row.cash.filled_lots!=r.risk.filled ||
        !add(capital.filled,r.risk.filled)) return false;
  }
  return true;
}

bool Session::DailyReceipt::matches(const Replay::Projection* projection) const {
  if (!projection || !projection->cut || !delivery || !sink ||
      delivery->projection()!=projection || amendments.size()!=projection->amendments.size())
    return false;
  for (U i=0;i<amendments.size();++i) {
    const auto& row=projection->amendments[i];
    if (amendments[i]!=DailyAmendment{{projection->cut->generation,row.order},
          row.request,row.filled,row.accepted ? AmendOutcome::Accepted : AmendOutcome::Rejected})
      return false;
  }
  return true;
}

// Do not accept cached confirmations. Each read, including the final one
// after writer startup, rechecks the exact committed snapshot, lookup only.
std::shared_ptr<const Session::DailyPage> Session::read_daily_page(
    const DailyHistoryStream& stream,U index) {
  auto page=stream.load(index);
  if (!page || page->history.cuts.empty() || page->history.terms.empty() ||
      page->history.cuts.size()!=page->receipts.size()) return {};
  for (std::size_t n=0;n<page->receipts.size();++n) {
    const auto& entry=page->receipts[n];
    const auto* projection=page->history.cuts[n];
    if (!entry.matches(projection)) return {};
  }
  if (!stream.verify(index,*page)) return {};
  for (const auto& entry:page->receipts) {
    using Status=MemorySettlementDeliveryV1::Status;
    if (entry.delivery->status()!=Status::Confirmed) {
      if (entry.delivery->resolve(*entry.sink)!=Status::Confirmed) return {};
      continue;
    }
    const auto& approved=*entry.delivery->candidate_;
    const auto now=entry.sink->lookup(approved.key);
    if (!now || now->key!=approved.key || now->committed!=approved.committed) return {};
  }
  return page;
}

// Rebuild the signed-off baseline first, then use exactly the live revision
// path, including its protection of existing today/yesterday offsets.
bool Session::restore_daily_book(const DailyRestart& plan) {
  const U days=plan.stream?plan.stream->days:plan.history.size();
  if (!days) {
    if (!plan.retired_revoked.empty()) return false;
  } else {
    if (plan.retired_revoked.size()!=revoked_.size()) return false;
    for (U i=0;i<revoked_.size();++i) {
      if (plan.retired_revoked[i]>1) return false;
      if (plan.retired_revoked[i]) revoked_[i]=1;
    }
  }
  if (days) {
    auto book=std::make_shared<RollingAccountsV1>(limits_.max_open_layers,limits_.history_days);
    const auto first=live_.front().permit.scope;
    bool opening=true;
    for (U index=0;index<days;++index) {
      const auto page=plan.stream?read_daily_page(*plan.stream,index):nullptr;
      if (plan.stream && !page) return false;
      const auto& d=page?page->history:plan.history[index];
      if (d.cuts.empty() || d.terms.size()!=positions_.size()) return false;
      for (auto p:d.cuts) {
        if (!p || !p->cut) return false;
        const auto& cut=*p->cut;
        const auto& scope=cut.origin.cut.scope;
        if ((opening && scope!=plan.initial_scope) || !scope.valid() ||
            scope.tenant!=first.tenant || scope.partition!=first.partition ||
            scope.generation>=first.generation || cut.consumer!=limits_.consumer ||
            cut.origin.cut.first_loss || cut.local.cut.first_loss ||
            cut.accounts.size()!=capital_.size() || !add(sequence_,cut.lines.size())) return false;
        opening=false;
        for (const auto& row:cut.accounts) {
          const auto index=active().accounts_.find({row.terms.account});
          if (!index || row.terms.currency!=capital_[*index].terms.currency ||
              row.terms.opening_balance!=capital_[*index].terms.opening_balance) return false;
        }
      }
      if (!book->settle_cut(d.cuts,d.marks,d.order,d.terms,d.protected_today,true)) return false;
    }
    if (book->daily_size()!=positions_.size()) return false;
    for (auto& p:positions_) {
      const auto value=book->position(p.account,p.venue,p.instrument);
      if (!value || !book->statement({p.account,p.venue,p.instrument})) return false;
      p.carried=*value;
    }
    for (auto& c:capital_) {
      const auto& a=book->accounts().at(c.terms.account);
      c.base_available=a.available>0 ? U(a.available) : 0;
    }
    book_=std::move(book);
  } else if (plan.initial_scope!=live_.front().permit.scope) return false;
  if (plan.edits.empty() && !plan.prior_edits.empty()) return false;
  if (!plan.edits.empty()) {
    Revision revision;
    std::shared_ptr<const DailyPage> page;
    const auto load=[&](U index) -> const RollingAccountsV1::HistoryDay* {
      if (!plan.stream) return &plan.history[index];
      page.reset();
      page=read_daily_page(*plan.stream,index);
      return page?&page->history:nullptr;
    };
    if (!capture_revision(revision) ||
        !prepare_history_stream(revision,book_->revision(),days,load,plan.edits,plan.prior_edits) ||
        !publish_revision(revision)) return false;
  }
  for (const auto& batch:plan.revisions) {
    Revision revision;
    if (!capture_revision(revision) ||
        !prepare_revision(revision,batch.predecessor,batch.changes) ||
        !publish_revision(revision)) return false;
  }
  if (book_->revision()!=plan.revision || plan.accounts.size()!=capital_.size() ||
      plan.positions.size()!=positions_.size()) return false;
  std::vector<bool> cash_seen(capital_.size()),position_seen(positions_.size());
  for (const auto& row:plan.accounts) {
    const auto i=active().accounts_.find({row.account});
    if (!i || cash_seen[*i] || exposure(row.account)!=row.risk) return false;
    cash_seen[*i]=true;
  }
  for (const auto& row:plan.positions) {
    const auto i=active().instruments_.find({row.account,row.venue,row.instrument});
    if (!i || position_seen[*i] || position(row.account,row.venue,row.instrument)!=row.lots)
      return false;
    position_seen[*i]=true;
  }
  return true;
}

std::unique_ptr<Session::DailyCheckpoint> Session::prepare_daily_checkpoint(
    const Config& config,const std::filesystem::path& path,
    const runtime::ReplaySealV1& seal,const Replay::BudgetPool& pool) try {
  if (runtime::HotPathIoScopeV1::active()) return {};
  auto point=std::unique_ptr<DailyCheckpoint>(new DailyCheckpoint);
  point->cursor_=Replay::open_impl(config,path,seal,&pool,&point->candidate_);
  if (!point->cursor_) return {};
  point->cursor_->advance(UINT64_MAX);
  if (!point->cursor_->complete()) return {};
  return point;
} catch (...) { return {}; }

std::unique_ptr<Session> Session::resume_daily(
    std::span<const DailyArchive> archives,const DailyRestart& plan,const Replay::BudgetPool& pool,
    const DailyAuthority& trusted,std::vector<FencedCounterV1::Channel>& channels) try {
  if (runtime::HotPathIoScopeV1::active() || !channels.empty() || archives.empty() ||
      !plan.payload_bytes || archives.size()>plan.limits.segments ||
      !valid(archives.back().config,plan.grant) || !trusted || !trusted(archives,plan)) return {};
  DailyTimings times;
  using Timer=std::chrono::steady_clock;
  auto start=Timer::now();
  auto mark=[&](U& sum) {
    const auto now=Timer::now();
    sum+=std::chrono::duration_cast<std::chrono::nanoseconds>(now-start).count();
    start=now;
  };
  // Require an exact lookup-only downstream receipt per projection, in
  // history order. An absent or uncertain receipt cannot authorize a retry.
  if (plan.stream && (!plan.history.empty() || !plan.receipts.empty() ||
      !plan.stream->days || !plan.stream->load || !plan.stream->verify)) return {};
  std::size_t checked=0;
  for (const auto& day:plan.history) for (auto projection:day.cuts) {
    if (!projection || checked>=plan.receipts.size()) return {};
    const auto& entry=plan.receipts[checked++];
    if (!entry.matches(projection) ||
        entry.delivery->resolve(*entry.sink)!=MemorySettlementDeliveryV1::Status::Confirmed)
      return {};
  }
  if (checked!=plan.receipts.size()) return {};
  U pending=0;
  std::vector<Tariff> closing;
  if (plan.stream || !plan.history.empty()) {
    if (plan.stream) {
      for (U day=0;day<plan.stream->days;++day) {
        const auto page=read_daily_page(*plan.stream,day);
        if (!page) return {};
        if (day+1==plan.stream->days)
          for (const auto& t:page->history.terms) closing.push_back(t.tariff);
      }
    } else {
      for (const auto& t:plan.history.back().terms) closing.push_back(t.tariff);
    }
    if (closing.empty()) return {};
  }
  std::unique_ptr<Session> out;
  // A cold prefix stays charged through the last approval, even when its
  // cursor has gone away. The live session never inherits that lease.
  std::vector<std::shared_ptr<const void>> cold_credits;
  std::vector<std::unique_ptr<MemorySettlementDeliveryV1>> evidence;
  std::vector<std::vector<FencedCounterV1::History>> ends(archives.size());
  std::vector<U> ids;
  std::unique_ptr<Replay> replay;
  std::set<std::filesystem::path> paths;
  for (std::size_t index=0;index<archives.size();++index) {
    const auto& a=archives[index];
    if (!valid(a.config,a.permit) || a.permit.term>=plan.grant.term ||
        a.permit.valid_from_ns>=plan.grant.valid_from_ns || !a.latest ||
        a.tariffs.empty() || a.local.empty() || a.origin_path.empty() || a.fresh.empty() ||
        a.fresh.native().find('\0')!=std::string::npos ||
        !std::filesystem::is_directory(std::filesystem::absolute(a.fresh).parent_path()) ||
        !paths.insert(std::filesystem::weakly_canonical(a.fresh)).second ||
        std::filesystem::exists(std::filesystem::symlink_status(a.fresh)) ||
        a.seal.cut.scope!=a.config.group || a.seal.cut.first_loss ||
        (a.seal.file.device==a.proof.origin.file.device && a.seal.file.inode==a.proof.origin.file.inode))
      return {};
    for (auto receiver:a.receivers) {
      if (!receiver) return {};
      auto h=receiver->history();
      if (!h || h->cut.inspection_only || h->cut.term!=a.permit.term ||
          h->cut.receiver_ns>plan.grant.valid_from_ns) return {};
      ends[index].push_back(std::move(*h));
    }
    auto proof=a.proof;
    proof.receivers=ends[index];
    mark(times.reconcile);
    std::unique_ptr<Group> checked;
    U prefix=0;
    if (auto* cp=a.checkpoint) {
      if (cp->consumed_.exchange(true)) return {};
      checked=std::move(cp->candidate_);
      replay=std::move(cp->cursor_);
      if (!replay || !checked || !replay->can_resume(a.config)) return {};
      prefix=replay->business_rows();
      if (!replay->extend_daily(*checked,a.local,a.seal,pool)) return {};
    } else {
      const auto available=plan.limits.bytes-(out?out->bytes_:0);
      replay=Replay::open_impl(a.config,a.local,a.seal,&pool,&checked,available);
      if (!replay || !checked) return {};
      cold_credits.push_back(std::move(checked->history_->recovery_reservation));
    }
    if (!add(times.prefix_rows,prefix) ||
        !add(times.delta_rows,replay->business_rows()-prefix)) return {};
    mark(times.load);
    replay->advance(UINT64_MAX);
    mark(times.replay);
    auto receipt=MemorySettlementDeliveryV1::prepare_current(*replay,plan.limits.consumer,
        a.local,proof,a.receivers,a.latest,pool,plan.payload_bytes);
    if (!receipt) return {};
    mark(times.reconcile);
    evidence.push_back(std::move(receipt));
    if (!out) {
      std::vector<Replay::Funding> funding;
      for (const auto& row:proof.accounts) funding.push_back(row.terms);
      out=bootstrap(a.config,a.permit,plan.limits,funding,a.fresh,{},&a.local,&a.seal,
                    a.tariffs,closing,std::move(checked));
      if (!out) return {};
    } else {
      business::Budget budget;
      if (!budget.compute(a.config) || budget.bytes>plan.limits.bytes-out->bytes_ ||
          budget.fills>(plan.limits.bytes-out->bytes_-budget.bytes)/sizeof(U)) return {};
      Prepared next;
      next.permit=a.permit;
      next.sequence=prepare_sequence(a.config,budget.fills);
      next.group=std::move(checked);
      if (out->active().history_->rows.empty() || !out->arm(next,a.tariffs) ||
          !out->advance(a.permit.valid_from_ns)) return {};
    }
    auto& segment=out->live_.back();
    const U successor=index+1<archives.size()?archives[index+1].config.group.generation:0;
    if (segment.group->now_>plan.grant.valid_from_ns ||
        !out->restore_daily_risk(a,*replay,successor,ids) ||
        !out->verify_daily_orders(a,plan.working,pending)) return {};
    if (index+1<archives.size()) {
      segment.group->reports_only_=true;
      replay.reset();
    }
  }
  mark(times.rebuild);
  if (pending!=plan.working.size() || !out->restore_daily_book(plan)) return {};
  // Late fills interleave across segments. No hole or duplicate in the
  // combined owner sequence is permitted, even when gross balances agree.
  std::ranges::sort(ids);
  for (auto id:ids) if (!add(out->sequence_,1) || id!=out->sequence_) return {};
  mark(times.rebuild);
  if (!trusted(archives,plan)) return {};
  for (std::size_t i=0;i<archives.size();++i)
    if (!out->live_[i].group->start_writer(archives[i].fresh,archives[i].writer_io)) return {};
  if (plan.stream)
    for (U day=0;day<plan.stream->days;++day)
      if (!read_daily_page(*plan.stream,day)) return {};
  for (const auto& entry:plan.receipts) {
    if (!entry.matches(entry.delivery->projection())) return {};
    const auto& approved=*entry.delivery->candidate_;
    const auto now=entry.sink->lookup(approved.key);
    if (!now || now->key!=approved.key || now->committed!=approved.committed) return {};
  }
  for (const auto& item:evidence) if (!item->current()) return {};
  if (!trusted(archives,plan)) return {};
  // Do not call latest again after approval: it can revoke the grant.
  // Check both paths directly, rejecting a substituted file before reading.
  for (std::size_t i=0;i<archives.size();++i) {
    const auto& a=archives[i];
    // Only independent, immutable file reads may overlap. All control and
    // receiver callbacks stay on the owner, before this final pair of checks.
    if (a.seal.file.length>=(4ULL<<20)) {
      auto original=std::async(std::launch::async,[&] {
        return matches_original_cut(a.origin_path,a.proof.origin.file);
      });
      if (!matches_original_cut(a.local,a.seal.file) || !original.get()) return {};
    } else if (!matches_original_cut(a.local,a.seal.file) || !matches_original_cut(a.origin_path,a.proof.origin.file)) return {};
    for (std::size_t k=0;k<ends[i].size();++k)
      if (archives[i].receivers[k]->cut()!=ends[i][k].cut) return {};
  }
  auto proof=archives.back().proof;
  proof.receivers=ends.back();
  auto& live=out->live_.back();
  auto next=live.group->activate_reconciled(*replay,{proof,archives.back().receivers,
                                            plan.grant.term,plan.grant.valid_from_ns},pending!=0);
  if (next.empty()) return {};
  out->now_=plan.grant.valid_from_ns;
  out->last_term_=plan.grant.term;
  live.permit=plan.grant;
  mark(times.authorize);
  if (plan.timings) *plan.timings=times;
  channels.swap(next);
  return out;
} catch (...) { return {}; }

bool Session::rebuild(U segment,const std::filesystem::path& prefix,const runtime::ReplaySealV1& seal,
    U published_through,const std::filesystem::path& fresh) try {
  if (runtime::HotPathIoScopeV1::active() || !active().on_owner() || !safe() ||
      fresh.empty() || prefix==fresh || segment==live_.back().permit.scope.generation) return false;
  collect();
  if (live_.size()+draining_.size()+bool(next_.group)>=limits_.segments) return false;
  for (auto& s:live_) {
    if (s.permit.scope.generation!=segment) continue;
    auto& g=*s.group;
    if (s.group.use_count()!=1 || g.archive_progress().published!=published_through ||
        seal.cut.attempted>published_through || g.planned_bytes_>limits_.bytes-bytes_) return false;
    // A recovered group cannot release unsent reservations. Withdraw those
    // explicitly on the still-authoritative owner before attempting repair.
    for (const auto& lane:g.lanes_)
      if (!lane->view.sent && lane->prior_reserved) return false;
    auto restored=std::shared_ptr<Group>(new Group(g.history_->config));
    if (!restored->restore(prefix,seal,g.history_.get()) ||
        restored->reserved_!=g.reserved_ || restored->positions_!=g.positions_ ||
        restored->active_count()!=g.active_count()) return false;
    U index=0;
    for (U i=0;i<restored->history_->rows.size();++i) {
      const auto e=Group::Event::decode(restored->history_->rows[i].input);
      if (e.op==business::Op::Pair ||
          (e.op==business::Op::Report && e.fact.kind==MemoryRouteKindV1::Fill)) {
        if (index==s.sequence->size() || (*s.sequence)[index++]!=e.id) return false;
        if (e.op==business::Op::Pair &&
            (index==s.sequence->size() || (*s.sequence)[index++]!=e.id+1)) return false;
      }
    }
    // A local writer rebuild reuses the same verified owner. Cancellation
    // finality is an independent approval and never inferred from a row.
    for (U i=0;i<g.lanes_.size();++i)
      restored->lanes_[i]->cancel_final=g.lanes_[i]->cancel_final;
    if (index!=s.sequence->size() || !restored->start_writer(fresh,{})) return false;
    bytes_+=restored->planned_bytes_;
    drain(s.group);
    s.group.swap(restored);
    s.sampled_rows=0;
    return true;
  }
  return false;
} catch (...) { return false; }

bool Session::retry(U segment,const std::filesystem::path& fresh) {
  auto* g=find(segment);
  if (!g || !g->restart_archive(fresh)) return false;
  for (auto& s:live_) if (s.group.get()==g) s.sampled_rows=0;
  return true;
}

bool Session::retire(const MemorySettlementDeliveryV1& delivery,U through,
                     std::span<const RollingAccountsV1::Mark> marks) {
  const auto* one=&delivery;
  return retire({&one,1},through,marks);
}
bool Session::retire(std::span<const MemorySettlementDeliveryV1* const> receipts,U through,
                     std::span<const RollingAccountsV1::Mark> marks) {
  auto ticket=capture_retirement(through);
  if (!ticket || !prepare_retirement(*ticket,receipts,marks)) return false;
  // No worker owns this synchronous ticket. Leave writer cleanup to collect().
  ticket->reclaim_.reset();
  return publish_retirement(*ticket);
}

std::unique_ptr<Session::Retirement> Session::capture_retirement(U through) const {
  return capture_terminal(through,{});
}
std::unique_ptr<Session::Retirement> Session::capture_terminal(
    U through,std::span<const TerminalHold> terminal) const try {
  if (runtime::HotPathIoScopeV1::active() || owner_!=std::this_thread::get_id() ||
      !active().on_owner() || !safe()) return {};
  auto ticket=std::unique_ptr<Retirement>(new Retirement);
  ticket->prior_=book_;
  ticket->consumer_=limits_.consumer;
  ticket->positions_=positions_;
  ticket->adjustments_.reserve(capital_.size());
  for (const auto& c:capital_) ticket->adjustments_.push_back({c.terms});
  for (U i=0;i+1<live_.size();++i) {
    const auto& s=live_[i];
    const auto& g=*s.group;
    if (g.amendment_requests_.size()!=g.amendment_answers_.size()) return {};
    std::vector<U> verified;
    while (!terminal.empty() && terminal.front().generation==s.permit.scope.generation) {
      const auto& h=terminal.front();
      const auto account=g.accounts_.find({h.account});
      if (s.daily || !account || !h.lots) return {};
      if (verified.empty()) verified.resize(g.reserved_.size());
      if (!add(verified[*account],h.lots)) return {};
      terminal=terminal.subspan(1);
    }
    // A strict per-order terminal proof is required for every remaining
    // reserved lot. They remain frozen until receipt validation and publish.
    if (verified.empty() ? g.active_count()!=0 : verified!=g.reserved_) return {};
    // Both stores append only, within fixed capacities. Late corrections
    // invalidate publication, but cannot change any captured row or fill.
    ticket->parts_.push_back({g.history_,g.history_->rows.size(),s.sequence->size(),s.daily,std::move(verified)});
    ticket->pins_.push_back({s.group,{s.sequence,s.sequence->data()}});
    for (U k=0;k<positions_.size();++k)
      if (!move_position(ticket->positions_[k].carried,g.positions_[k])) return {};
    if (s.permit.scope.generation==through) {
      // Never publish a partial daily prefix while a live successor still
      // belongs to the same economic date. Intraday rotation is not a cut.
      if (!terminal.empty() || (s.daily &&
          (!live_[i+1].daily || live_[i+1].daily->instruments.front().tariff.day<=
                                s.daily->instruments.front().tariff.day))) return {};
      return ticket;
    }
  }
  return {};
} catch (...) { return {}; }

bool Session::prepare_retirement(Retirement& ticket,
    std::span<const MemorySettlementDeliveryV1* const> receipts,
    std::span<const RollingAccountsV1::Mark> marks,const RollingAccountsV1::DayEnd* daily) {
  return prepare_retirement(ticket,receipts,marks,
      std::span<const RollingAccountsV1::DayEnd>{daily,daily?1U:0U});
}

bool Session::prepare_retirement(Retirement& ticket,
    std::span<const MemorySettlementDeliveryV1* const> receipts,
    std::span<const RollingAccountsV1::Mark> marks,
    std::span<const RollingAccountsV1::DayEnd> ends) try {
  if (runtime::HotPathIoScopeV1::active() || ticket.attempted_) return false;
  ticket.attempted_=true;
  // The group pins prevent rebuild and retirement. Release them on every
  // exit, including failed preparation, before handing the ticket back.
  const auto pins=std::move(ticket.pins_);
  const auto prior=ticket.prior_.lock();
  if (!prior || receipts.empty() || receipts.size()!=ticket.parts_.size()) return false;
  std::map<U,Retirement::Adjustment*> accounts;
  for (auto& a:ticket.adjustments_) accounts.emplace(a.terms.account,&a);
  std::vector<const Replay::Projection*> cuts;
  std::vector<std::pair<U,U>> order;
  const bool daily=!ends.empty();
  std::vector<U> protected_today(ends.size());
  if (daily && ends.size()!=ticket.positions_.size()) return false;
  for (U i=0;i<receipts.size();++i) {
    const auto* receipt=receipts[i];
    const auto& part=ticket.parts_[i];
    const auto& original=*pins[i].group->history_;
    if (bool(part.daily)!=daily) return false;
    for (U j=0;j<ends.size();++j) {
      const auto& t=ends[j].tariff;
      const auto at=t.venue ? pins[i].group->instruments_.find({t.account,t.venue,t.instrument}) :
                             std::optional<std::size_t>{0};
      if (!at || (!t.venue && ends.size()!=1)) return false;
      const auto& item=part.daily->instruments[*at];
      if ((!ends[j].schedule.empty() && ends[j].schedule.size()!=receipts.size()) ||
          item.tariff!=ends[j].at(i) || item.held || !add(protected_today[j],item.protected_today)) return false;
    }
    if (!receipt || receipt->status()!=MemorySettlementDeliveryV1::Status::Confirmed ||
        !receipt->projection() || receipt->key().consumer!=ticket.consumer_ ||
        receipt->key().scope!=original.config.group) return false;
    const auto& history=receipt->prefix_.source_;
    if (!history || history->config!=original.config ||
        history->rows.size()!=part.rows) return false;
    for (U row=0;row<part.rows;++row)
      if (history->rows[row]!=original.rows[row]) return false;
    const auto& p=*receipt->projection();
    if (!p.cut || p.cut->accounts.size()!=accounts.size() || part.fills!=p.cut->lines.size() ||
        std::ranges::any_of(p.cut->receivers,[](const auto& end){return end.inspection_only;}))
      return false;
    for (const auto& a:p.cut->accounts) {
      auto& c=*accounts.at(a.terms.account);
      const auto account=pins[i].group->accounts_.find({a.terms.account});
      if (!account) return false;
      const auto* rate=daily ? &part.daily->accounts[*account] : nullptr;
      if (a.cash.working_lots!=(part.terminal.empty() ? 0 : part.terminal.at(*account)) ||
          !add(c.deduct,a.cash.filled_lots) ||
          a.terms.currency!=c.terms.currency ||
          a.terms.opening_balance!=c.terms.opening_balance ||
          a.terms.margin_per_lot!=(rate?rate->margin:c.terms.margin_per_lot) ||
          a.terms.fee_per_lot!=(rate?rate->fee:c.terms.fee_per_lot) ||
          (rate && a.cash.filled_lots!=rate->risk.filled)) return false;
    }
    for (U j=0;j<part.fills;++j) order.emplace_back(i,j);
    cuts.push_back(&p);
  }
  const auto sequence=[&](auto entry){return pins[entry.first].sequence[entry.second];};
  std::ranges::sort(order,{},sequence);
  if (!order.empty()) ticket.last_fill_=sequence(order.back());
  // successor() pins the same instrument references across all live segments.
  for (const auto& partition:pins.back().group->history_->config.partitions)
    if (std::ranges::none_of(marks,[&](const auto& mark){
      return mark.instrument==partition.reference.instrument;
    })) return false;
  auto book=std::make_shared<RollingAccountsV1>(*prior);
  if (daily) {
    if (!book->settle_cut(cuts,marks,order,ends,protected_today,true)) return false;
  } else if (std::ranges::any_of(ticket.parts_,[](const auto& p){return !p.terminal.empty();})) {
    if (!book->apply_terminal(cuts,marks,order)) return false;
  } else if (!book->apply_ordered(cuts,marks,order)) return false;
  for (const auto& p:ticket.positions_)
    if (book->position(p.account,p.venue,p.instrument)!=p.carried) return false;
  for (auto& c:ticket.adjustments_) {
    const auto& a=book->accounts().at(c.terms.account);
    c.available=a.available>0 ? U(a.available) : 0;
  }
  ticket.retired_.reserve(receipts.size());
  ticket.reclaim_=std::make_shared<Reclamation>();
  ticket.replacement_=std::move(book);
  return true;
} catch (...) { return false; }

bool Session::capture_revision(Revision& r,const Retirement* pending) const {
  if (runtime::HotPathIoScopeV1::active() || owner_!=std::this_thread::get_id() ||
      !active().on_owner() || !safe() || r.prior_ || r.attempted_ ||
      !live_.back().daily) return false;
  if (pending && (pending->published_ || !pending->replacement_ ||
                  pending->prior_.lock()!=book_ || pending->adjustments_.size()!=capital_.size())) return false;
  const auto& source=pending?pending->replacement_:book_;
  if (source->daily_size()!=positions_.size()) return false;
  r.prior_=source;
  r.pending_=pending!=nullptr;
  r.slots_=limits_.segments;
  return true;
}

bool Session::prepare_history(Revision& r,U expected,
    std::span<const RollingAccountsV1::HistoryDay> days,
    std::span<const execution::ExecutionCorrectionV2> edits,
    std::span<const execution::ExecutionCorrectionV2> prior) try {
  return prepare_history_stream(r,expected,days.size(),[days](U i){return &days[i];},edits,prior);
} catch (...) { return false; }

bool Session::prepare_history_stream(Revision& r,U expected,U count,const DayLoader& source,
    std::span<const execution::ExecutionCorrectionV2> edits,
    std::span<const execution::ExecutionCorrectionV2> prior) try {
  if (!source || runtime::HotPathIoScopeV1::active() || !r.prior_ || r.attempted_) return false;
  r.attempted_=true;
  const RollingAccountsV1::HistoryDay* last=nullptr;
  auto candidate=r.prior_->corrected_stream(expected,count,[&](U i) {
    last=source(i);
    return last;
  },edits,prior);
  if (!candidate || !last) return false;
  for (const auto& terms:last->terms) {
    const auto key=terms.tariff.key();
    const auto before=terms.tariff.venue?r.prior_->statement(key):r.prior_->statement();
    const auto after=terms.tariff.venue?candidate->statement(key):candidate->statement();
    if (!before || !after) return false;
    if (before->position!=after->position) {
      auto& c=r.changes_.emplace_back(Revision::Change{key,before->position,after->position});
      c.protected_today.resize(r.slots_);
    }
  }
  for (const auto& [account,totals]:candidate->accounts())
    r.credits_.push_back({account,totals.available>0 ? U(totals.available) : 0});
  r.replacement_=std::move(candidate);
  return true;
} catch (...) { return false; }

bool Session::prepare_revision(Revision& r,U expected,
    std::span<const RollingAccountsV1::RevisionDay> changes) try {
  if (runtime::HotPathIoScopeV1::active() || !r.prior_ || r.attempted_) return false;
  r.attempted_=true;
  auto candidate=r.prior_->revised(expected,changes);
  if (!candidate) return false;
  std::map<RollingAccountsV1::Key,U> depth;
  for (const auto& c:changes) ++depth[c.terms.tariff.key()];
  for (const auto& [key,count]:depth) {
    const auto legacy=!std::get<1>(key);
    const auto before=legacy ? r.prior_->closings() : r.prior_->closings(key);
    const auto after=legacy ? candidate->closings() : candidate->closings(key);
    if (before.size()<count || after.size()!=before.size()) return false;
    const auto& a=before[before.size()-count];
    const auto& b=after[after.size()-count];
    // A mark correction alone does not approve new fee or reserve rates.
    if (a.row.version==b.row.version && a.terms!=b.terms) return false;
    if (before.back().row.position!=after.back().row.position) {
      auto& delta=r.changes_.emplace_back(Revision::Change{
          key,before.back().row.position,after.back().row.position});
      delta.protected_today.resize(r.slots_);
    }
  }
  for (const auto& [account,totals]:candidate->accounts())
    r.credits_.push_back({account,totals.available>0 ? U(totals.available) : 0});
  r.replacement_=std::move(candidate);
  return true;
} catch (...) { return false; }

// Work along the evidenced carry direction. A short's buys are offsets,
// just as a long's sells are. The worst excursion across interleaved live
// segments is bounded by the sum of their adverse prefix extrema. After
// a quantity correction, count every opposing fill instead. If the bound
// admits a reversal, the original offset split cannot be proved here.
bool Session::protect_offsets(Revision::Change& r,U skip) const {
  constexpr auto limit=RollingAccountsV1::position_limit;
  if (r.protected_today.size()<live_.size() || skip>=live_.size() ||
      r.prior < -limit || r.prior>limit || r.corrected < -limit || r.corrected>limit ||
      (r.prior && r.corrected && (r.prior<0)!=(r.corrected<0))) return false;
  const bool short_side=r.prior<0 || r.corrected<0;
  auto balance=short_side ? -r.prior : r.prior;
  const auto delta=(short_side ? -r.corrected : r.corrected)-balance;
  // Only a strictly ordered series of disjoint execution ranges can
  // credit a preceding segment's net opens to the next segment's prefix.
  // Interleaving or corrections retain the conservative sum of extrema.
  bool ordered=true;
  U last=0;
  for (U i=skip;i<live_.size();++i) {
    const auto& s=live_[i];
    if (!s.daily || r.index>=s.daily->instruments.size() || !s.sequence) return false;
    if (s.daily->instruments[r.index].reordered) ordered=false;
    if (s.sequence->empty()) continue;
    if (s.sequence->front()<=last) ordered=false;
    last=s.sequence->back();
  }
  U day=0,overnight=0,held=0,cushion=0;
  for (U i=skip;i<live_.size();++i) {
    const auto& s=live_[i];
    if (!s.daily || r.index>=s.daily->instruments.size()) return false;
    const auto& item=s.daily->instruments[r.index];
    if (item.tariff.day!=day) {
      day=item.tariff.day;
      overnight=U(balance);
      cushion=U(std::min(balance,balance+delta));
    }
    if (ordered) cushion=U(std::min(balance,balance+delta));
    const auto raw=s.group->positions_[r.index];
    if (raw==INT64_MIN || item.gross>U(INT64_MAX)) return false;
    const U magnitude=U(raw<0 ? -raw : raw);
    if (magnitude>item.gross || (item.gross-magnitude)%2) return false;
    const auto net=short_side ? -raw : raw;
    const U offsets=net<0 ? (item.gross+magnitude)/2 : (item.gross-magnitude)/2;
    const U adverse=item.reordered ? offsets : (short_side ? U(item.high) : U(0)-U(item.low));
    if (adverse>cushion || offsets<item.protected_today) return false;
    cushion-=adverse;
    const U prior=std::min(overnight,offsets-item.protected_today);
    overnight-=prior;
    r.protected_today[i-skip]=offsets-prior;
    // Reserve every pending lot of this exact key until independent
    // finality. A reduction must leave those lots available overnight.
    if (!add(held,item.held) || !move_position(balance,net) ||
        balance<0 || balance>limit || balance+delta<0 || balance+delta>limit ||
        (delta<0 && (overnight<U(-delta) || held>overnight-U(-delta)))) return false;
  }
  return true;
}

bool Session::publish_revision(Revision& r,Retirement* pending) {
  if (runtime::HotPathIoScopeV1::active() || owner_!=std::this_thread::get_id() ||
      !active().on_owner() || !safe() || !r.replacement_ || r.published_ ||
      r.pending_!=(pending!=nullptr) || r.position_conflict_ ||
      r.credits_.size()!=capital_.size()) return false;
  if (pending) {
    if (pending->published_ || pending->replacement_!=r.prior_ ||
        pending->prior_.lock()!=book_ || pending->adjustments_.size()!=capital_.size() ||
        pending->positions_.size()!=positions_.size()) return false;
  } else if (book_!=r.prior_) return false;
  auto& positions=pending?pending->positions_:positions_;
  for (auto& c:r.credits_) {
    const auto at=active().accounts_.find({c.account});
    if (!at) return false;
    if (!pending && live_.back().daily && !daily_exposure(*at,0,capital_[*at].filled,c.available)) return false;
    c.index=*at;
  }
  for (auto& change:r.changes_) {
    const auto [id,venue,instrument]=change.key;
    const auto at=venue ? active().instruments_.find({id,venue,instrument}) : std::optional<std::size_t>{0};
    if (!at || (!venue && positions.size()!=1) || positions[*at].account!=id ||
        positions[*at].carried!=change.prior) return false;
    change.index=*at;
    if (!protect_offsets(change,pending?pending->parts_.size():0)) {
      r.position_conflict_=true;
      return false;
    }
  }
  // All candidate position/credit checks have succeeded. The ordinary
  // retirement guard can still reject a late report, stale cut or reader.
  if (pending) {
    const auto exchange=[&] {
      for (auto& c:r.credits_) std::swap(pending->adjustments_[c.index].available,c.available);
      for (auto& change:r.changes_) std::swap(positions[change.index].carried,change.corrected);
      pending->replacement_.swap(r.replacement_);
    };
    exchange();
    if (!publish_retirement(*pending)) {
      exchange();
      return false;
    }
  } else {
    for (const auto& change:r.changes_) positions[change.index].carried=change.corrected;
    for (const auto& c:r.credits_) capital_[c.index].base_available=c.available;
    book_.swap(r.replacement_);
  }
  for (const auto& change:r.changes_)
    for (U i=0;i<live_.size();++i)
      live_[i].daily->instruments[change.index].protected_today=change.protected_today[i];
  r.published_=true;
  return true;
}

bool Session::publish_retirement(Retirement& ticket) {
  return publish_checked_retirement(ticket,false);
}

bool Session::Retirement::finish_daily_primaries() {
  return finish_daily_primaries_with_stats({});
}

bool Session::Retirement::finish_daily_primaries_with_stats(std::span<PrimaryJoin> observations) {
  if (runtime::HotPathIoScopeV1::active() || !published_ || retired_.empty()) return false;
  if (!observations.empty() && observations.size()!=retired_.size()) return false;
  std::fill(observations.begin(),observations.end(),PrimaryJoin{});
  for (const auto& segment:retired_) {
    const auto& group=*segment.group;
    if (!segment.daily || !group.in_process() || group.on_owner() || !group.stopped_) return false;
    // request_archive_stop ran on the owner. No live source remains, so
    // this worker exclusively owns the same join as the ticket destructor.
    using Clock=std::chrono::steady_clock;
    Clock::time_point start;
    if (!observations.empty()) {
      const auto before=group.archive_progress();
      observations.front()={before.published,before.local.confirmed,before.in_flight,before.queued};
      start=Clock::now();
    }
    const auto writer=group.writer_->snapshot();
    if (!observations.empty())
      observations.front().phase=writer->phase.load(std::memory_order_relaxed);
    writer->worker.join();
    const auto end=observations.empty() ? Clock::time_point{} : Clock::now();
    const auto p=group.archive_progress();
    if (!observations.empty()) {
      observations.front().io=writer->timing.io;
      observations.front().longest_write_ns=writer->timing.longest_write_ns;
      observations.front().longest_sync_ns=writer->timing.longest_sync_ns;
      observations.front().join_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(end-start).count();
    }
    // A successful early readback is not proof that the same file still
    // exists at reclamation. Reject even byte-identical replacements.
    if (writer->early_seal) {
      if (!observations.empty()) {
        observations.front().early_seal=1;
        start=Clock::now();
      }
      const bool valid=writer->result.seal &&
          matches_original_cut(writer->primary_path,writer->result.seal->file);
      if (!observations.empty())
        observations.front().recheck_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now()-start).count();
      if (!valid) return false;
    }
    if (!observations.empty()) {
      observations.front().verified=p.local.verified;
      observations=observations.subspan(1);
    }
    if (p.local.state!=runtime::AsyncArchiveWorkerV1::State::Drained ||
        p.local.verified!=p.published) return false;
  }
  return true;
}

bool Session::Retirement::join_daily_replicas(std::span<ReplicaJoin> observations) {
  if (runtime::HotPathIoScopeV1::active() || !published_ || retired_.empty() ||
      observations.size()!=retired_.size()) return false;
  std::fill(observations.begin(),observations.end(),ReplicaJoin{});
  for (const auto& segment:retired_) {
    const auto& group=*segment.group;
    if (!segment.daily || !group.in_process() || group.on_owner() || !group.stopped_) return false;
    auto& out=observations.front();
    observations=observations.subspan(1);
    const auto mirror=group.writer_->snapshot(true);
    if (!mirror) continue;
    // No replacement after request_archive_stop. A failed replica is
    // observed as-is, never used to release or credit the primary.
    const auto p=group.replica_progress();
    if (!p) return false;
    out={p->attempt,p->published,p->local.confirmed,p->in_flight,p->queued};
    const auto start=std::chrono::steady_clock::now();
    mirror->worker.join();
    out.join_ns=std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now()-start).count();
    out.final_confirmed=mirror->worker.progress().confirmed;
  }
  return true;
}

bool Session::publish_checked_retirement(Retirement& ticket,bool checkpoint) {
  if (runtime::HotPathIoScopeV1::active() || owner_!=std::this_thread::get_id() ||
      !active().on_owner() || !safe() ||
      ticket.published_ || !ticket.replacement_ || ticket.prior_.lock()!=book_ ||
      ticket.parts_.size()>=live_.size()) return false;
  const U count=ticket.parts_.size();
  for (U i=0;i<count;++i) {
    const auto& s=live_[i];
    const auto& part=ticket.parts_[i];
    if (s.group->history_!=part.history.lock() || s.group->history_->rows.size()!=part.rows ||
        s.sequence->size()!=part.fills || s.group.use_count()!=1 ||
        (part.terminal.empty() ? s.group->active_count()!=0 : part.terminal!=s.group->reserved_))
      return false;
  }
  for (U i=count;i<live_.size();++i)
    if (!live_[i].sequence->empty() && live_[i].sequence->front()<=ticket.last_fill_) return false;
  for (U i=0;i<capital_.size();++i) {
    const auto& a=capital_[i];
    const auto& change=ticket.adjustments_[i];
    // Recheck the surviving segments in the same owner turn, including
    // orders accepted while the candidate was being prepared.
    if (a.filled<change.deduct || (live_.back().daily &&
        !daily_exposure(i,count,a.filled-change.deduct,change.available))) return false;
    if (checkpoint) {
      // Native retirement records the post-cut gross exposure. A loss
      // can exhaust credit after preparation while later orders are live.
      // Check every account before publishing any receipt or moving a pin.
      U held=0;
      for (U j=count;j<live_.size();++j)
        if (live_[j].daily || !add(held,live_[j].group->reserved_[i])) return false;
      if (!detail::counter_cash({change.available,a.terms.margin_per_lot,a.terms.fee_per_lot},
            a.filled-change.deduct,held,detail::PendingFees::ReserveWorking)) return false;
    }
  }

  // One owner turn. Deduct only retired fills from the *current* counters.
  // Reservations, later fills and order handles remain on their live segments.
  for (U i=0;i<capital_.size();++i) {
    capital_[i].filled-=ticket.adjustments_[i].deduct;
    capital_[i].base_available=ticket.adjustments_[i].available;
  }
  book_.swap(ticket.replacement_);
  positions_.swap(ticket.positions_);
  ticket.published_=true;
  for (U i=0;i<count;++i) {
    auto& s=live_[i];
    const U sequence_bytes=s.sequence->capacity()*sizeof(U)+(s.daily?s.daily->bytes():0);
    if (ticket.reclaim_) {
      (void)s.group->request_archive_stop();
      draining_.push_back({{},ticket.reclaim_,s.group->planned_bytes_+sequence_bytes});
      ticket.retired_.push_back(std::move(s));
    } else {
      bytes_-=sequence_bytes;
      drain(s.group);
    }
  }
  live_.erase(live_.begin(),live_.begin()+count);
  return true;
}
} // namespace gtrader::execution_projection

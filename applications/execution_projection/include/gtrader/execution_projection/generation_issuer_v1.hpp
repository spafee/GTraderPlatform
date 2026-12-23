#pragma once

#include <gtrader/execution_projection/memory_generation_v1.hpp>
#include <gtrader/execution_projection/in_memory_execution_v1.hpp>
#include <gtrader/runtime/simulated_epoch_fence_v1.hpp>
#include <gtrader/execution_projection/simulated_counter_v1.hpp>
#include <gtrader/execution_projection/system_config_v1.hpp>
#include <charconv>
#include <string>
#include <vector>

namespace gtrader::execution_projection {

// Offline, sole account log. The trusted coordinator supplies the exact
// committed effect count (including genesis policy) at takeover. Neither a
// missing file nor an ambiguous grant can be converted to a fresh account.
class GenerationIssuerV1 {
  using Word=std::uint64_t;
  using Model=MemoryGenerationV1;
  using Fact=MemoryRouteFactV1;
  using Fence=runtime::SimulatedEpochFenceV1;
  using Mode=runtime::SimulatedFenceOpenV1;
  using Token=runtime::SimulatedFenceTokenV1;
public:
  using Window=Model::Window;
  using Policy=Model::Policy;
  using Cut=Model::Cut;
  enum class Evidence { Archive,FencedCounter,TradingDay };
  // The unused tail is retired, never rolled into a second grant.
  struct DayEnd {
    Word trading_day,position,available;
    std::vector<Window> working;
    bool operator==(const DayEnd&) const=default;
  };
  enum class Open { Bootstrap,Takeover,Continue };
  // This is a capacity choice, never an increase to an account risk limit.
  static Policy daily_policy(Policy p,const SystemConfigV1& config) {
    p.slots=config.daily_order_slots;
    return p;
  }
  // The trusted coordinator keeps the entire value, not just the segment
  // number. Bases identify the original one-lot working orders exactly.
  struct Checkpoint {
    Word segment{},previous_revision{},spent{},position{},available{};
    std::vector<Word> working;
    bool operator==(const Checkpoint&) const=default;
  };
  static constexpr std::size_t max_working=8;
private:
  const Evidence evidence_;
  std::optional<Fence> log_;
  Word segment_{};
  Token token_{};
  // The cursor's position counts spent slots including working orders.
  Model cursor_;
  std::optional<Window> outstanding_;
  std::vector<Window> working_;
  Word revision_{};
  bool ready_{},closed_{};

  std::string identity(const Policy& p) const {
    const auto& s=p.scope;
    std::string key=evidence_==Evidence::Archive ? "generation-1" :
        evidence_==Evidence::TradingDay ? "trading-day-1" : "generation-counter-1";
    for (Word v:{s.tenant_id,s.account_id,s.venue_id,s.instrument_id,s.venue_session_id,
                 s.producer_id,s.partition_key,s.epoch,s.trading_day,s.book_id,s.feed_id,
                 s.feed_partition,s.feed_epoch,p.limit,p.slots,p.cash,p.margin,p.commission,
                 p.first_plan,p.first_intent,p.first_order,p.first_reservation,p.first_submit,
                 p.first_fill,Word(p.limit_ticks),Word(p.fill_ticks)})
      key+=" "+std::to_string(v);
    return key;
  }
  static std::filesystem::path segment_path(std::filesystem::path path,Word index) {
    if (index) path+=".segment."+std::to_string(index);
    return path;
  }
  std::string encoded(const Policy& p,const Checkpoint& cp) const {
    auto value=identity(p)+" cut";
    for (Word v:{cp.segment,cp.previous_revision,cp.spent,cp.position,cp.available})
      value+=" "+std::to_string(v);
    for (Word base:cp.working) value+=" "+std::to_string(base);
    return value;
  }
  bool restore_cut(const Checkpoint& cp) {
    const auto& p=cursor_.policy_;
    if (!cp.segment || !cp.previous_revision || !p.slots || p.slots>maximum_daily_order_slots_v1 ||
        !cp.spent || cp.spent%p.slots || cp.spent>p.limit ||
        cp.working.size()>max_working || cp.position>cp.spent ||
        cp.spent-cp.position!=cp.working.size() || !p.margin || !p.commission ||
        cursor_.cost_<p.margin || cp.spent>p.cash/cursor_.cost_ ||
        cp.available!=p.cash-cp.spent*cursor_.cost_) return false;
    const auto windows=cp.spent/p.slots;
    if (windows>UINT64_MAX-p.scope.epoch || windows>UINT64_MAX-p.scope.feed_epoch)
      return false;
    for (Word base:cp.working) {
      if (base>=cp.spent || base%p.slots ||
          (!working_.empty() && base<=working_.back().base)) return false;
      auto scope=p.scope;
      scope.epoch+=base/p.slots;
      scope.feed_epoch+=base/p.slots;
      working_.push_back({scope,base,p.slots});
    }
    cursor_.scope_.epoch+=windows;
    cursor_.scope_.feed_epoch+=windows;
    cursor_.position_=cp.spent;
    cursor_.available_=cp.available;
    segment_=cp.segment;
    return true;
  }
  // Physical slots never expand a risk allowance. The last grant may be
  // smaller than a full day. Only the terminal cut may settle that prefix.
  std::optional<Window> next_window(Model& model) const {
    if (evidence_!=Evidence::TradingDay) return model.issue();
    if (model.issued_ || !model.cost_ || model.position_>=model.limit_) return {};
    auto policy=model.policy_;
    policy.slots=std::min({policy.slots,model.limit_-model.position_,model.available_/model.cost_});
    Model funded(policy);
    funded.position_=model.position_;
    funded.available_=model.available_;
    funded.scope_=model.scope_;
    auto result=funded.issue();
    if (result) model.issued_=true;
    return result;
  }
  bool commit(const std::string& record) {
    if (log_->submit(token_,revision_+1,record)!=runtime::SimulatedFenceSubmitV1::Applied) {
      ready_=false;
      return false;
    }
    ++revision_;
    return true;
  }
  void advance(bool hold) {
    if (hold) working_.push_back(*outstanding_);
    cursor_.position_+=outstanding_->count;
    cursor_.available_-=cursor_.cost_*outstanding_->count;
    ++cursor_.scope_.epoch;
    ++cursor_.scope_.feed_epoch;
    cursor_.issued_=false;
    outstanding_.reset();
  }
  bool replay(const std::string& record) {
    if (outstanding_) {
      if (evidence_==Evidence::TradingDay &&
          (record.starts_with("day-open-order ") || record.starts_with("day-flat-orders "))) {
        const bool hold=record.starts_with("day-open-order ");
        const auto digits=record.substr(record.find(' ')+1);
        Word used{};
        const auto parsed=std::from_chars(digits.data(),digits.data()+digits.size(),used);
        if (parsed.ec!=std::errc{} || digits!=std::to_string(used) ||
            used>outstanding_->count || (hold && !used)) return false;
        outstanding_->count=used;
        advance(hold);
        closed_=true;
        return true;
      }
      if (outstanding_->count!=cursor_.size_ ||
          (record!="sealed" && record!="working")) return false;
      advance(record=="working");
      return true;
    }
    if (!closed_ && record=="issued" && working_.size()<max_working) {
      outstanding_=next_window(cursor_);
      return outstanding_.has_value();
    }
    for (auto i=working_.begin();i!=working_.end();++i) {
      if (record=="filled "+std::to_string(i->base)) {
        working_.erase(i);
        return true;
      }
    }
    return false;
  }
  static bool archived(const Window& w,std::span<const Fact> rows,
                       const std::filesystem::path& file) {
    MemorySidecarV1 a(file,w.scope,MemorySidecarOpenModeV1::RecoverExisting);
    return std::ranges::equal(a.facts(),rows) && a.healthy();
  }
public:
  GenerationIssuerV1(const std::filesystem::path& path,Policy p,Open mode,
                     Word expected,Word manager,const Checkpoint* cp=nullptr,
                     Evidence evidence=Evidence::Archive)
      :evidence_(evidence),cursor_(p) {
    if (evidence==Evidence::TradingDay) {
      if (!p.slots || p.slots>maximum_daily_order_slots_v1) return;
    } else if (evidence!=Evidence::Archive && evidence!=Evidence::FencedCounter) return;
    // Reserve disjoint event IDs for accepted orders before any grant.
    if (evidence!=Evidence::Archive && (!p.limit || p.first_fill>UINT64_MAX-p.limit ||
        p.first_fill+p.limit>UINT64_MAX-(p.limit-1))) return;
    working_.reserve(max_working);
    if ((mode!=Open::Bootstrap && mode!=Open::Continue && mode!=Open::Takeover) ||
        !manager || (mode==Open::Bootstrap && cp) || (mode==Open::Continue && !cp) ||
        ((mode==Open::Takeover)!=(expected!=0)) || (cp && !restore_cut(*cp))) return;
    const runtime::SimulatedFenceScopeV1 scope{p.scope.tenant_id,p.scope.producer_id,
                                               p.scope.partition_key};
    const auto header=cp ? encoded(p,*cp) : identity(p);
    if (mode==Open::Continue) {
      // Only the successor creation reads its predecessor. Never create
      // the destination until the old log is durably closed to new grants.
      Fence prior(segment_path(path,segment_-1),scope,Mode::RecoverExistingStrict);
      const auto snapshot=prior.exact_snapshot();
      if (!snapshot || snapshot->effects.empty() ||
          snapshot->effects.size()!=cp->previous_revision+1 ||
          snapshot->effects.back().first!=snapshot->effects.size() ||
          snapshot->effects.back().second!="retire "+header) return;
    }
    log_.emplace(segment_path(path,segment_),scope,
                 expected ? Mode::RecoverExistingStrict : Mode::CreateNewStrict);
    const auto before=log_->exact_snapshot();
    if (!before || before->effects.size()!=expected ||
        (expected && (before->effects.front().second!=header ||
                      before->effects.back().second.starts_with("retire ")))) return;
    const auto result=log_->compare_and_grant(before->term,manager);
    const auto* grant=std::get_if<Token>(&result);
    if (!grant) return;
    token_=*grant;
    // A previous manager could have submitted between the snapshot and CAS.
    const auto after=log_->exact_snapshot();
    if (!after || after->term!=token_.term || after->effects!=before->effects) return;
    if (!expected) {
      ready_=commit(header);
      return;
    }
    for (const auto& [id,record]:after->effects) {
      if (id!=++revision_ || (id>1 && !replay(record))) return;
    }
    ready_=true;
  }
  // Publish the candidate to a surviving coordinator before retirement.
  // A lost response is resolved by checking the predecessor, never by
  // reissuing the previous window. No in-flight allocation may disappear.
  [[nodiscard]] std::optional<Checkpoint> checkpoint() const {
    if (!ready() || closed_ || outstanding_ || !cursor_.position_ || segment_==UINT64_MAX) return {};
    Checkpoint cp{segment_+1,revision_,cursor_.position_,position(),available(),{}};
    for (const auto& w:working_) cp.working.push_back(w.base);
    return cp;
  }
  [[nodiscard]] bool retire(const Checkpoint& cp) {
    if (checkpoint()!=cp || !commit("retire "+encoded(cursor_.policy_,cp))) return false;
    ready_=false;
    return true;
  }
  [[nodiscard]] bool ready() const {return ready_ && cursor_.issuer_==::getpid();}
  [[nodiscard]] Word revision() const {return revision_;}
  [[nodiscard]] Word reserved() const {return working_.size();}
  [[nodiscard]] Word position() const {return cursor_.position()-reserved();}
  // An issued but not yet reconciled window is charged in full.
  [[nodiscard]] Word available() const {
    return cursor_.available()-(outstanding_ ? cursor_.cost_*outstanding_->count : 0);
  }
  // Build the entire single-lot owner before consuming a grant. A failed
  // allocation or a stale manager must never expose a tradable window.
  // The caller still has to fence the independent account and bind a gateway.
  [[nodiscard]] std::unique_ptr<InMemoryExecutionV1> prepare_day(
      runtime::EventEnvelopeV1 initial,contracts::MarketReferenceV1 reference,
      Word quote_count,Word max_age,Word config_version, bool overrun=false) {
    if (evidence_!=Evidence::TradingDay || !ready() || outstanding_ || closed_ ||
        overrun!=(cursor_.position_!=0) || working_.size()>=max_working ||
        quote_count<cursor_.size_ || !max_age || !config_version) return {};
    const auto& p=cursor_.policy_;
    Model preview(p);
    preview.scope_=cursor_.scope_;
    preview.position_=cursor_.position_;
    preview.available_=cursor_.available_;
    const auto w=next_window(preview);
    if (!w || p.first_intent<2) return {};
    const auto& s=w->scope;
    const auto side=contracts::Side::Buy;
    if (w->base>UINT64_MAX-p.slots) return {};
    for (auto first:{p.first_submit,p.first_order,p.first_reservation,p.first_plan})
      if (first>UINT64_MAX-(w->base+p.slots-1)) return {};
    std::vector<oms::Order> orders(p.slots);
    std::vector<InMemoryExecutionSlotV1> slots(p.slots);
    for (Word i=0;i<p.slots;++i) {
      const auto k=w->base+i;
      orders[i]={s.tenant_id,p.first_order+k,1,s.account_id,s.venue_id,s.instrument_id,1,side};
      slots[i]={p.first_submit+k,0,0,p.first_order+k,1,p.first_reservation+k,p.first_plan+k};
    }
    const strategy_sim::StrategyIntentConfigV1 strategy{
        {s.tenant_id,s.feed_id,s.feed_partition,s.feed_epoch},s.account_id,s.book_id,
        s.venue_id,s.instrument_id,side,p.limit_ticks,1,p.first_intent+w->base-1,
        quote_count,max_age};
    auto owner=std::make_unique<InMemoryExecutionV1>(
        risk::QuantityRiskScopeV1{s.tenant_id,s.account_id,s.instrument_id},w->count,
        execution::IngressStreamV1{s.tenant_id,s.producer_id,s.partition_key,s.epoch},
        s.venue_session_id,initial,orders,slots,5,strategy,std::move(reference),
        MemoryProtectionV1{static_cast<std::uint32_t>(s.trading_day),0,0,config_version});
    if (!owner->healthy() || grant()!=w) return {};
    owner->session_->daily_grant=w->count;
    return owner;
  }
  [[nodiscard]] std::optional<Window> outstanding() const {
    return ready() ? outstanding_ : std::nullopt;
  }
  // Normal daily startup uses a single pre-open grant. Only an explicit
  // overrun after a fully reconciled window can obtain another one.
  [[nodiscard]] std::optional<Window> issue() {
    if (evidence_==Evidence::TradingDay && cursor_.position_) return {};
    return grant();
  }
  [[nodiscard]] std::optional<Window> overflow() {
    if (evidence_!=Evidence::TradingDay || !cursor_.position_) return {};
    return grant();
  }
  [[nodiscard]] std::optional<DayEnd> day_end() const {
    if (!ready() || !closed_) return {};
    return DayEnd{cursor_.scope_.trading_day,position(),available(),working_};
  }
private:
  [[nodiscard]] std::optional<Window> grant() {
    if (!ready() || closed_ || outstanding_ || working_.size()>=max_working) return {};
    const auto w=next_window(cursor_);
    if (!w || !commit("issued")) return {};
    outstanding_=w;
    return w;
  }
  // No fallback on archive errors. The evidence contract is fixed at
  // genesis and bound to every successor checkpoint. A disputed or already
  // consumed receiver cannot supply a fresh exclusive claim.
  bool verify(const Model& model,const Cut& c,bool hold,bool late,
              std::span<const Fact> rows,const std::filesystem::path* file,
              SimulatedCounterV1* counter) const {
    if (evidence_==Evidence::Archive)
      return file && model.check(c,rows,hold) && archived(c.window,rows,*file);
    return counter && counter->scope()==c.window.scope && counter->fenced() &&
           counter->orders().size()==c.window.count && counter->reserved_lots()==Word(hold) &&
           counter->position_lots()==static_cast<std::int64_t>(c.window.count-hold) &&
           model.check(c,counter->facts(),hold,late ? Model::Stream::Late : Model::Stream::Counter) &&
           counter->claim_recovery();
  }
  // final means complete evidence at this cut. A working order requires
  // explicit external confirmation and keeps its entire one-lot charge.
  [[nodiscard]] bool settle(Cut c,bool last_working,std::span<const Fact> rows,
                            const std::filesystem::path* path,SimulatedCounterV1* counter) {
    if (!ready() || !outstanding_ || outstanding_->count!=cursor_.size_ || c.window!=*outstanding_ ||
        c.reserved!=reserved()+last_working ||
        c.position!=position()+cursor_.size_-last_working) return false;
    c.reserved-=reserved();
    c.position+=reserved();
    if (!verify(cursor_,c,last_working,false,rows,path,counter) ||
        !commit(last_working ? "working" : "sealed")) return false;
    advance(last_working);
    return true;
  }
  // Recheck the entire original window, including the delayed final fill.
  // Fees and margin were already withheld. Never credit the cash twice.
  [[nodiscard]] bool close(Cut c,std::span<const Fact> rows,
                           const std::filesystem::path* path,SimulatedCounterV1* counter) {
    if (!ready() || outstanding_ || !c.final || !c.isolated || c.available!=available() ||
        !reserved() || c.reserved!=reserved()-1 || c.position!=position()+1) return false;
    const auto i=std::ranges::find(working_,c.window);
    if (i==working_.end()) return false;
    auto policy=cursor_.policy_;
    policy.slots=i->count;
    Model old(policy);
    old.position_=i->base;
    old.available_-=i->base*old.cost_;
    old.scope_=i->scope;
    if (old.issue()!=c.window) return false;
    c.position=i->base+i->count;
    c.available=old.available_-i->count*old.cost_;
    c.reserved=0;
    if (!verify(old,c,false,true,rows,path,counter) ||
        !commit("filled "+std::to_string(i->base))) return false;
    working_.erase(i);
    return true;
  }
public:
  // Cut.window.count is the independently observed prefix length. Final
  // balances must include all previous holds and exclude unused slots.
  [[nodiscard]] bool finish_day(Cut c,bool hold,SimulatedCounterV1& counter) {
    if (evidence_!=Evidence::TradingDay || !ready() || !outstanding_ || closed_ ||
        !c.isolated || !c.final || c.window.scope!=outstanding_->scope ||
        c.window.base!=outstanding_->base || c.window.count>outstanding_->count ||
        (hold && !c.window.count) || c.reserved!=reserved()+hold ||
        c.position!=position()+c.window.count-hold ||
        c.available!=cursor_.available_-cursor_.cost_*c.window.count) return false;
    const Word used=c.window.count;
    if (used) {
      auto policy=cursor_.policy_;
      policy.slots=used;
      Model prefix(policy);
      prefix.position_=cursor_.position_;
      prefix.available_=cursor_.available_;
      prefix.scope_=cursor_.scope_;
      c.reserved-=reserved();
      c.position+=reserved();
      if (prefix.issue()!=c.window || !verify(prefix,c,hold,false,{},nullptr,&counter)) return false;
    } else if (counter.scope()!=c.window.scope || !counter.fenced() || !counter.facts().empty() ||
               !counter.orders().empty() || counter.position_lots() || counter.reserved_lots() ||
               !counter.claim_recovery()) return false;
    if (!commit(std::string(hold ? "day-open-order " : "day-flat-orders ")+std::to_string(used)))
      return false;
    outstanding_->count=used;
    advance(hold);
    closed_=true;
    return true;
  }
  [[nodiscard]] bool reconcile(Cut c,bool hold,std::span<const Fact> rows,
                               const std::filesystem::path& path) {
    return settle(c,hold,rows,&path,nullptr);
  }
  [[nodiscard]] bool close_working(Cut c,std::span<const Fact> rows,
                                   const std::filesystem::path& path) {
    return close(c,rows,&path,nullptr);
  }
  [[nodiscard]] bool reconcile(Cut c,bool hold,SimulatedCounterV1& counter) {
    return settle(c,hold,{},nullptr,&counter);
  }
  [[nodiscard]] bool close_working(Cut c,SimulatedCounterV1& counter) {
    return close(c,{},nullptr,&counter);
  }
};
} // namespace gtrader::execution_projection

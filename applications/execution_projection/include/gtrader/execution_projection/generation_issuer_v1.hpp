#pragma once

#include <gtrader/execution_projection/memory_generation_v1.hpp>
#include <gtrader/execution_projection/in_memory_execution_v1.hpp>
#include <gtrader/runtime/simulated_epoch_fence_v1.hpp>
#include <gtrader/execution_projection/simulated_counter_v1.hpp>
#include <gtrader/execution_projection/system_config_v1.hpp>
#include <gtrader/execution_projection/order_carry_v1.hpp>
#include <gtrader/runtime/plugin_digest_v1.hpp>
#include <charconv>
#include <mutex>
#include <map>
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
    Policy::Opening opening{};
    bool operator==(const DayEnd&) const=default;
  };
  enum class Open { Bootstrap,Takeover,Continue };
  // This is a capacity choice, never an increase to an account risk limit.
  static Policy daily_policy(Policy p,const SystemConfigV1& config) {
    p.slots=config.daily_order_slots;
    return p;
  }
  struct Overnight {
    Policy policy;
    OrderCarryV1::DayBook book;
  };
  // The external coordinator pins a unique, immutable cut ID to the
  // complete book. Always derive from the gross account limit exactly once.
  // Available cash in the fenced cut already excludes the carried holds.
  [[nodiscard]] static std::optional<Overnight> overnight_policy(
      Policy gross,const SystemConfigV1& config,Word cut_id,
      const OrderCarryV1::DayBook& prior,const OrderCarryV1::DayBook& candidate) {
    using Carry=OrderCarryV1;
    const auto& s=gross.scope;
    const auto& b=candidate.balance;
    if (!cut_id || gross.opening!=Policy::Opening{} || !config.daily_order_slots ||
        config.daily_order_slots>maximum_daily_order_slots_v1 ||
        s.trading_day!=candidate.day.yyyymmdd || b.position>=gross.limit ||
        b.reserved>=gross.limit-b.position) return {};
    auto verified=Carry::overnight(prior,candidate.day,b,candidate.orders);
    if (!verified) return {};
    for (const auto& order:verified->orders) {
      const auto& old=order.origin.scope;
      if (old.tenant_id!=s.tenant_id || old.account_id!=s.account_id ||
          old.book_id!=s.book_id || old.instrument_id!=s.instrument_id ||
          old.venue_id!=s.venue_id || old.venue_session_id==s.venue_session_id) return {};
    }
    gross.opening={cut_id,prior.day.yyyymmdd,b.position,b.reserved,b.available,gross.cash,gross.limit};
    gross.limit-=b.position+b.reserved;
    gross.cash=std::min(gross.cash,b.available);
    return Overnight{daily_policy(gross,config),std::move(*verified)};
  }
  // The trusted coordinator keeps the entire value, not just the segment
  // number. Bases identify the original one-lot working orders exactly.
  struct Checkpoint {
    Word segment{},previous_revision{},spent{},position{},available{};
    std::vector<Word> working;
    bool operator==(const Checkpoint&) const=default;
  };
private:
  std::size_t max_working{};
  const Evidence evidence_;
  std::optional<Fence> log_;
  Word segment_{};
  Token token_{};
  // The cursor's position counts spent slots including working orders.
  Model cursor_;
  std::optional<Window> outstanding_;
  std::vector<Window> working_;
  Word revision_{},recovery_revision_{};
  bool ready_{},closed_{},deficit_{};
  // In-process simulator only. Manager takeover for the same strict journal
  // must find the surviving gateway. No registry lookup on either hot path.
  using Block=std::atomic<bool>;
  static_assert(Block::is_always_lock_free);
  struct Control {
    Block blocked{false};
    Word incarnation{};
    std::atomic<Word> term{};
    std::mutex mutex;
  };
  inline static std::mutex registry_mutex_;
  inline static std::map<std::filesystem::path,std::weak_ptr<Control>> blocks_;
  std::shared_ptr<Control> control_;
  std::shared_ptr<Block> block_;
  bool attach(const std::filesystem::path& path) {
    std::error_code error;
    const auto key=std::filesystem::canonical(path,error);
    if (error) return false;
    std::lock_guard lock(registry_mutex_);
    std::erase_if(blocks_,[](const auto& item){return item.second.expired();});
    auto& entry=blocks_[key];
    control_=entry.lock();
    if (!control_) entry=control_=std::make_shared<Control>();
    // The owner pins the registry entry even when no issuer is alive.
    block_=std::shared_ptr<Block>(control_,&control_->blocked);
    return true;
  }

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
    if (p.working_capacity!=default_daily_order_slots_v1)
      key+=" working "+std::to_string(p.working_capacity);
    if (p.opening.cut_id) {
      key+=" overnight-2";
      for (Word v:{p.opening.cut_id,p.opening.previous_day,p.opening.position,p.opening.reserved,
                   p.opening.available,p.opening.cash_cap,p.opening.gross_limit})
        key+=" "+std::to_string(v);
    }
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
    // A fence effect has a 1024-byte wire limit, including "retire ".
    // Keep short legacy records byte-identical. The coordinator retains
    // the complete checkpoint; verify its canonical digest on every open.
    if (value.size()<=1024-7) return value;
    std::array<std::uint8_t,32> digest{};
    if (!runtime::plugin_sha256_bytes_v1(
        {reinterpret_cast<const std::uint8_t*>(value.data()),value.size()},digest)) return {};
    constexpr char hex[]="0123456789abcdef";
    std::string compact="generation-cut-sha256-v1 ";
    for (auto b:digest) {
      compact+=hex[b>>4];
      compact+=hex[b&15];
    }
    return compact;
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
  using Balance=OrderCarryV1::Balance;
  static std::string adjustment(Word prior,Word next,Balance b) {
    return "carry "+std::to_string(prior)+" "+std::to_string(next)+" "+
        std::to_string(b.position)+" "+std::to_string(b.reserved)+" "+std::to_string(b.available);
  }
  // Keep an existing grant charged in full. Never resize, replace or
  // retroactively fund a live window. A deficit requires a separate fence.
  bool apply_adjustment(Word prior,Word next,Balance b,bool restoring,bool resume=false) {
    auto& p=cursor_.policy_;
    auto& o=p.opening;
    if (evidence_!=Evidence::TradingDay || !prior || o.cut_id!=prior || next<=prior ||
        closed_ || cursor_.position_ || !cursor_.cost_ || cursor_.cost_<p.margin ||
        (deficit_ && !resume)) return false;
    const bool excess=b.position>o.gross_limit || b.reserved>o.gross_limit-b.position;
    const auto limit=excess ? 0 : o.gross_limit-b.position-b.reserved;
    const auto cash=std::min(b.available,o.cash_cap);
    const bool deficit=excess || (outstanding_ &&
        (outstanding_->count>limit || outstanding_->count>cash/cursor_.cost_));
    if (resume && (deficit || !outstanding_)) return false;
    if (!restoring) {
      // Stop new submissions before touching the journal. An uncertain
      // commit leaves the sender closed, never reopens it on an error.
      if (deficit) block_->store(true,std::memory_order_release);
      auto record=adjustment(prior,next,b);
      if (resume) record.replace(0,5,deficit_ ? "reset" : "renew");
      if (!commit(record)) return false;
    }
    o.cut_id=next;
    o.position=b.position;
    o.reserved=b.reserved;
    o.available=b.available;
    if (deficit) {
      // Replay preserves the isolation until an explicit recovery cut.
      deficit_=true;
      return true;
    }
    if (resume) recovery_revision_=revision_;
    deficit_=false;
    cursor_.limit_=p.limit=limit;
    cursor_.available_=p.cash=cash;
    return true;
  }
  bool replay(const std::string& record) {
    const bool reset=record.starts_with("reset ");
    if (deficit_!=reset) return false;
    const bool resume=reset || record.starts_with("renew ");
    if (resume || record.starts_with("carry ")) {
      Word prior{},next{};
      Balance b{};
      const char* input=record.data()+6;
      const auto end=record.data()+record.size();
      for (auto* v:{&prior,&next,&b.position,&b.reserved,&b.available}) {
        const auto parsed=std::from_chars(input,end,*v);
        if (parsed.ec!=std::errc{}) return false;
        input=parsed.ptr;
        if (input<end && *input==' ') ++input;
      }
      auto expected=adjustment(prior,next,b);
      if (resume) expected.replace(0,5,reset ? "reset" : "renew");
      return record==expected && apply_adjustment(prior,next,b,true,resume);
    }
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
    if (p.opening!=Policy::Opening{} && (evidence!=Evidence::TradingDay ||
        !p.opening.cut_id || !p.opening.previous_day || p.opening.previous_day>=p.scope.trading_day ||
        p.opening.position>UINT64_MAX-p.limit ||
        p.opening.reserved>UINT64_MAX-p.limit-p.opening.position ||
        p.opening.gross_limit!=p.limit+p.opening.position+p.opening.reserved ||
        p.cash!=std::min(p.opening.available,p.opening.cash_cap))) return;
    if (evidence==Evidence::TradingDay) {
      if (!p.slots || p.slots>maximum_daily_order_slots_v1) return;
    } else if (evidence!=Evidence::Archive && evidence!=Evidence::FencedCounter) return;
    // Reserve disjoint event IDs for accepted orders before any grant.
    if (evidence!=Evidence::Archive && (!p.limit || p.first_fill>UINT64_MAX-p.event_span() ||
        p.first_fill+p.event_span()>UINT64_MAX-(p.event_span()-1))) return;
    if (!p.working_capacity || !p.slots || !p.limit) return;
    max_working=std::min(p.working_capacity,1+(p.limit-1)/p.slots);
    if (max_working>working_.max_size()) return;
    try { working_.reserve(max_working); } catch (const std::bad_alloc&) { return; }
    if ((mode!=Open::Bootstrap && mode!=Open::Continue && mode!=Open::Takeover) ||
        !manager || (mode==Open::Bootstrap && cp) || (mode==Open::Continue && !cp) ||
        ((mode==Open::Takeover)!=(expected!=0)) || (cp && !restore_cut(*cp))) return;
    const runtime::SimulatedFenceScopeV1 scope{p.scope.tenant_id,p.scope.producer_id,
                                               p.scope.partition_key};
    const auto header=cp ? encoded(p,*cp) : identity(p);
    if (header.empty()) return;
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
    std::unique_lock<std::mutex> lock;
    if (p.opening.cut_id) {
      if (!attach(segment_path(path,segment_))) return;
      lock=std::unique_lock(control_->mutex);
    }
    const auto result=log_->compare_and_grant(before->term,manager);
    const auto* grant=std::get_if<Token>(&result);
    if (!grant) return;
    token_=*grant;
    if (control_) control_->term.store(token_.term);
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
    if (deficit_ && block_) block_->store(true,std::memory_order_release);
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
    if (checkpoint()!=cp) return false;
    const auto binding=encoded(cursor_.policy_,cp);
    if (binding.empty() || !commit("retire "+binding)) return false;
    ready_=false;
    return true;
  }
  [[nodiscard]] bool ready() const {
    return ready_ && !requires_fence() && cursor_.issuer_==::getpid() &&
           (!control_ || control_->term.load()==token_.term);
  }
  [[nodiscard]] bool requires_fence() const {return deficit_ || (block_ && block_->load());}
  static WindowGuardV1::Binding binding(const Window& w) {
    const auto& s=w.scope;
    return {{s.tenant_id,s.account_id,s.venue_id,s.instrument_id,s.venue_session_id,
             s.producer_id,s.partition_key,s.epoch,s.trading_day,s.book_id,s.feed_id,
             s.feed_partition,s.feed_epoch,w.base,w.count}};
  }
  // Serialized issuer calls only. Even a deficit must produce an explicit denial.
  [[nodiscard]] std::optional<WindowGuardV1::Observation> observe_window(
      Word incarnation,Word challenge) const {
    if (!control_ || cursor_.issuer_!=::getpid()) return {};
    std::lock_guard lock(control_->mutex);
    if (!ready_ || token_.term!=control_->term.load() || !outstanding_ || closed_ ||
        !incarnation || incarnation!=control_->incarnation || !challenge ||
        evidence_!=Evidence::TradingDay) return {};
    return WindowGuardV1::Observation{binding(*outstanding_),incarnation,challenge,
        token_.term,revision_,cursor_.policy_.opening.cut_id,recovery_revision_,ready()};
  }
  [[nodiscard]] std::shared_ptr<WindowGuardV1> bind_window_guard(
      InMemoryExecutionV1& owner,Word incarnation,Word ttl_ns) {
    if (!control_ || cursor_.issuer_!=::getpid()) return {};
    std::lock_guard lock(control_->mutex);
    if (!ready() || !incarnation || control_->incarnation || !ttl_ns || ttl_ns>1000000000ULL ||
        !owner.on_owner_thread() || !owner.session_ || owner.session_->running ||
        owner.session_->gateway || owner.session_->remote_guard || !outstanding_ ||
        !block_ || owner.session_->carry_block!=block_ ||
        owner.session_->scope!=outstanding_->scope ||
        owner.session_->daily_grant!=outstanding_->count) return {};
    auto guard=std::make_shared<WindowGuardV1>(binding(*outstanding_),incarnation,ttl_ns);
    control_->incarnation=incarnation;
    return owner.session_->remote_guard=guard;
  }
  [[nodiscard]] Word revision() const {return revision_;}
  [[nodiscard]] Word reserved() const {return working_.size();}
  [[nodiscard]] Word position() const {return cursor_.position()-reserved();}
  // An issued but not yet reconciled window is charged in full.
  [[nodiscard]] Word available() const {
    if (requires_fence()) return 0;
    return cursor_.available()-(outstanding_ ? cursor_.cost_*outstanding_->count : 0);
  }
private:
  bool matches_carry(Word prior,Word next,const OrderCarryV1::DayBook& trusted) const {
    const auto& p=cursor_.policy_;
    const auto& o=p.opening;
    if (!prior || prior!=o.cut_id || next<=prior || trusted.orders.empty() ||
        trusted.day.yyyymmdd!=p.scope.trading_day ||
        trusted.balance!=Balance{o.position,o.reserved,o.available}) return false;
    const auto& s=trusted.orders.front().origin.scope;
    return s.tenant_id==p.scope.tenant_id && s.account_id==p.scope.account_id &&
           s.instrument_id==p.scope.instrument_id && s.book_id==p.scope.book_id &&
           s.venue_id==p.scope.venue_id;
  }
public:
  // Cold control plane only. The coordinator binds each increasing ID to
  // exactly one complete, isolated observation and keeps its order evidence.
  // Failure is never permission to resume a fenced sender.
  [[nodiscard]] std::optional<OrderCarryV1::DayBook> adjust_carry(
      Word prior,Word next,const OrderCarryV1::DayBook& trusted,
      const OrderCarryV1::DayBook& observed) {
    if (!control_) return {};
    std::lock_guard lock(control_->mutex);
    if (!ready() || !matches_carry(prior,next,trusted)) return {};
    auto verified=OrderCarryV1::revise(trusted,observed);
    if (!verified || !apply_adjustment(prior,next,verified->balance,false) || deficit_) return {};
    return verified;
  }
  // Resume only the same owner, same grant, and a verified continuation
  // of the disputed book. No term change alone releases a blocked sender.
  [[nodiscard]] std::optional<OrderCarryV1::DayBook> recover_carry(
      Word prior,Word next,const OrderCarryV1::DayBook& trusted,
      const OrderCarryV1::DayBook& observed,InMemoryExecutionV1& owner,
      SimulatedCounterV1& proof) {
    if (!control_) return {};
    std::lock_guard lock(control_->mutex);
    if (!ready_ || cursor_.issuer_!=::getpid() || control_->term.load()!=token_.term ||
        !outstanding_ || !block_ || !owner.on_owner_thread() || !owner.session_ ||
        owner.session_->carry_block!=block_ || owner.session_->scope!=outstanding_->scope ||
        owner.session_->daily_grant!=outstanding_->count || !matches_carry(prior,next,trusted))
      return {};
    if (!block_->load()) {
      const auto& guard=owner.session_->remote_guard;
      if (!guard || guard->permits()) return {};
      block_->store(true,std::memory_order_release);
    }
    auto verified=OrderCarryV1::revise(trusted,observed);
    if (!verified) return {};
    const auto& b=verified->balance;
    const auto& o=cursor_.policy_.opening;
    if (b.position>o.gross_limit || b.reserved>o.gross_limit-b.position ||
        outstanding_->count>o.gross_limit-b.position-b.reserved || !cursor_.cost_ ||
        outstanding_->count>std::min(b.available,o.cash_cap)/cursor_.cost_ ||
        !owner.reserve_carry_reopen(proof)) return {};
    try {
      // If a previous recovery committed before the live release, the
      // journal may already be healthy. Require another full observation.
      const bool ok=apply_adjustment(prior,next,verified->balance,false,true) && !deficit_;
      owner.release_carry_reopen(ok);
      if (!ok || block_->load()) return {};
    } catch (...) {
      owner.release_carry_reopen(false);
      throw;
    }
    return verified;
  }
  [[nodiscard]] Policy::Opening opening() const {return cursor_.policy_.opening;}
  // Build the entire single-lot owner before consuming a grant. A failed
  // allocation or a stale manager must never expose a tradable window.
  // The caller still has to fence the independent account and bind a gateway.
  [[nodiscard]] std::unique_ptr<InMemoryExecutionV1> prepare_day(
      runtime::EventEnvelopeV1 initial,contracts::MarketReferenceV1 reference,
      Word quote_count,Word max_age,Word config_version, bool overrun=false) try {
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
    const auto pages=::sysconf(_SC_PHYS_PAGES),page_size=::sysconf(_SC_PAGESIZE);
    if (pages<=0 || page_size<=0 || Word(pages)>UINT64_MAX/Word(page_size)) return {};
    const Word physical=Word(pages)*Word(page_size);
    // One-lot daily model: order, counter routing indexes, OMS and
    // worst-case queued facts, plus every original quote.
    if (quote_count>physical/64 || p.slots>(physical-quote_count*64)/4096) return {};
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
    owner->session_->carry_block=block_;
    return owner;
  } catch (const std::bad_alloc&) { return {}; }
    catch (const std::length_error&) { return {}; }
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
    return DayEnd{cursor_.scope_.trading_day,position(),available(),working_,cursor_.policy_.opening};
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
           model.check(c,counter->facts(),hold,late ? Model::Stream::Late : Model::Stream::Counter,
                       evidence_==Evidence::TradingDay) &&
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

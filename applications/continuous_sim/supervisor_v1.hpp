#pragma once
#include <algorithm>
#include <array>
#include <string_view>
#include <gtrader/execution_projection/continuous_trading_v1.hpp>
#include <thread>
#include <gtrader/runtime/service_thread_v1.hpp>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <sys/stat.h>

namespace gtrader::execution_projection {
using runtime::ServiceThreadV1;

class SupervisorV1 final {
  using U=std::uint64_t;
  using Session=ContinuousTradingV1;
  using Path=std::filesystem::path;
  using Tickets=std::vector<std::weak_ptr<const Session::Evidence>>;
public:
  // Causes can overlap. Samples count polls, events count rising edges,
  // duration is the observed interval, and peak is in the cause's own units.
  enum class Cause { Backlog, Stalled, Writer, Standby, Capacity, Disk, Protection,
                     Isolated, CopyLost, Telemetry, Count };
  static constexpr std::array<std::string_view,std::size_t(Cause::Count)> names{
      "backlog","stalled","writer_failed","standby","capacity","disk",
      "protected","isolated","copy_lost","telemetry_dropped"};
  using Measurement=runtime::ServiceAlarmV1;
  using Measurements=std::array<Measurement,names.size()>;
  using Counts=std::array<U,names.size()>;
  struct Policy {
    U sample_ms=10,silence_ms=5000,stall_ms=200,retries=2,min_disk=64ULL<<20;
    // Immutable controller evidence. Only the cold audit worker probes paths.
    std::function<bool()> retained{};
    U full_audit_ms{};
  };
private:
  // Retrying a standby is not progress by the primary writer.
  struct Trend { U rows{},since{},tries{},last_attempt{}; };
  Session& session_;
  Path dir_;
  Policy policy_;
  std::map<U,Trend> trends_;
  std::shared_ptr<std::atomic<bool>> blocked_=std::make_shared<std::atomic<bool>>(true);
  std::atomic<U> heartbeat_{},checked_{};
  std::atomic<bool> pressure_{true},missing_{};
  std::mutex mutex_;
  Tickets tickets_;
  U switches_{},failures_{},warnings_{},drops_{},previous_drops_{};
  Measurements reasons_{};
  static U now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  }
  bool stale(U stamp) const { return (now()-stamp)/1000000>=policy_.silence_ms; }
  struct Stamp {
    std::array<U,8> stat{};
    U checked{};
    std::weak_ptr<const Session::Evidence> proof;
  };
  // Private to the background audit loop. A stale pointer cannot match a
  // new proof, even if its address and pathname have been reused.
  std::map<const Session::Evidence*,Stamp> observations_;
  // This must outlive no state accessed by audit().
  ServiceThreadV1 worker_;
  void audit_copy(const std::shared_ptr<const Session::Evidence>& copy) {
    if (!policy_.full_audit_ms) { (void)copy->check();return; }
    struct stat st{};
    if (::lstat(copy->path.c_str(),&st) || !S_ISREG(st.st_mode)) {
      copy->lost=true;
      return;
    }
#if defined(__APPLE__)
    const auto c=st.st_ctimespec,m=st.st_mtimespec;
#else
    const auto c=st.st_ctim,m=st.st_mtim;
#endif
    const std::array fields{U(st.st_dev),U(st.st_ino),U(st.st_size),U(st.st_nlink),
                            U(c.tv_sec),U(c.tv_nsec),U(m.tv_sec),U(m.tv_nsec)};
    auto& last=observations_[copy.get()];
    const auto t=now();
    if (last.proof.lock()==copy && last.stat==fields &&
        (t-last.checked)/1000000<policy_.full_audit_ms) return;
    if (copy->check()) last={fields,t,copy};
  }
  void audit() {
    std::error_code ec;
    auto space=std::filesystem::space(dir_,ec);
    bool low=ec || space.available<policy_.min_disk;
    Tickets snapshot;
    { std::lock_guard lock(mutex_);snapshot=tickets_; }
    for (auto& ticket:snapshot)
      if (auto copy=ticket.lock()) audit_copy(copy);
    std::erase_if(observations_,[](const auto& item){return item.second.proof.expired();});
    if (policy_.retained && !policy_.retained()) missing_=true;
    pressure_=low;
    checked_=now();
    if (missing_ || low || stale(heartbeat_)) *blocked_=true;
  }
public:
  SupervisorV1(Session& s,Path dir):SupervisorV1(s,std::move(dir),Policy{}) {}
  SupervisorV1(Session& s,Path dir,Policy policy):session_(s),dir_(std::move(dir)),policy_(policy) {
    if (!policy.sample_ms || policy.sample_ms>=policy.silence_ms ||
        !session_.attach_guard(blocked_)) throw std::invalid_argument("supervisor");
    heartbeat_=now();
    audit();
    *blocked_=pressure_.load() || missing_.load();
    worker_.start([this](const std::atomic<bool>& stop){
      try {
        while (!stop.load()) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
          audit();
        }
      } catch (...) { pressure_=true;*blocked_=true; }
    });
  }
  ~SupervisorV1() {
    *blocked_=true;
    worker_.request_stop();
    worker_.join();
  }
  // A trusted loss detector provides the independently attested opening
  // scope and new grant. Fence all reachable receivers even on partial loss.
  static std::unique_ptr<Session> recover(const BusinessGroupConfigV1& config,
      const Path& file,const runtime::ReplaySealV1& seal,
      MemoryBusinessGroupV1::Replay::Reconciliation proof,
      std::span<FencedCounterV1* const> receivers,
      std::span<const FencedCounterV1::Channel> prior,
      MemorySettlementDeliveryV1::Latest latest,const MemoryBusinessGroupV1::Replay::BudgetPool& pool,
      const Session::Restart& restart,std::vector<FencedCounterV1::Channel>& channels) try {
    if (runtime::HotPathIoScopeV1::active() || receivers.empty() ||
        receivers.size()!=prior.size() || !channels.empty()) return {};
    bool fenced=true;
    for (std::size_t i=0;i<receivers.size();++i)
      if (!receivers[i] || (!receivers[i]->revoke(prior[i]) && !receivers[i]->cut())) fenced=false;
    if (!fenced) return {};
    std::vector<FencedCounterV1::History> histories;
    for (auto venue:receivers) {
      auto h=venue->history();
      if (!h) return {};
      histories.push_back(std::move(*h));
    }
    proof.receivers=histories;
    return Session::resume(config,file,seal,proof,receivers,std::move(latest),pool,restart,channels);
  } catch (...) { return {}; }
  // A controller restart is one transaction across every retained segment.
  // Revoke all reachable old channels before inspecting potentially stale data.
  static std::unique_ptr<Session> recover_daily(std::span<const Session::DailyArchive> archives,
      const Session::DailyRestart& plan,const MemoryBusinessGroupV1::Replay::BudgetPool& pool,
      const Session::DailyAuthority& trusted,std::vector<FencedCounterV1::Channel>& channels) try {
    if (runtime::HotPathIoScopeV1::active() || archives.empty() || !channels.empty()) return {};
    if (!fence_daily(archives)) return {};
    return Session::resume_daily(archives,plan,pool,trusted,channels);
  } catch (...) { return {}; }

  // Existing sessions only. Never split one account or an existing economic
  // group because some bindings are unresolved. The controller must attest
  // that this is a complete partition of the affected risk and settlement
  // books, with no cross-group claims. All evidence is immutable for the call.
  struct DailyGroup {
    std::span<const Session::DailyArchive> archives;
    const Session::DailyRestart& plan;
    Session::DailyAuthority trusted;
  };
  using Independent=std::function<bool(std::span<const DailyGroup>)>;
  struct GroupRecovery {
    std::unique_ptr<Session> owner;
    std::vector<FencedCounterV1::Channel> channels;
  };

  // Empty means independence could not be established. Otherwise results
  // follow group order. An empty owner stays fenced until a new independent
  // query and grant pass recover_daily for that entire group.
  [[nodiscard]] static std::vector<GroupRecovery> recover_independent(
      std::span<const DailyGroup> groups,const MemoryBusinessGroupV1::Replay::BudgetPool& pool,
      const Independent& independent) try {
    if (runtime::HotPathIoScopeV1::active() || groups.empty()) return {};
    bool fenced=true;
    for (const auto& g:groups)
      if (!fence_daily(g.archives)) fenced=false;
    if (!fenced || !independent || !disjoint(groups) || !independent(groups)) return {};
    // Allocate all result slots before any new channel is issued. Each
    // resume is the ordinary atomic daily recovery with its own authority.
    std::vector<GroupRecovery> out(groups.size());
    for (std::size_t i=0;i<groups.size();++i) {
      const auto& g=groups[i];
      out[i].owner=Session::resume_daily(g.archives,g.plan,pool,g.trusted,out[i].channels);
    }
    return out;
  } catch (...) { return {}; }

private:
  static bool fence_daily(std::span<const Session::DailyArchive> archives) {
    if (archives.empty()) return false;
    bool fenced=true;
    for (const auto& a:archives) {
      if (a.receivers.empty() || a.receivers.size()!=a.prior.size()) fenced=false;
      for (std::size_t i=0;i<a.receivers.size();++i) {
        auto venue=a.receivers[i];
        if (!venue || i>=a.prior.size() || (!venue->revoke(a.prior[i]) && !venue->cut())) fenced=false;
      }
    }
    return fenced;
  }

  static bool disjoint(std::span<const DailyGroup> groups) {
    std::set<std::pair<U,U>> accounts,partitions;
    std::set<const FencedCounterV1*> receivers;
    std::set<Path> writers;
    for (const auto& group:groups) {
      const auto& grant=group.plan.grant.scope;
      if (!grant.valid() || !partitions.emplace(grant.tenant,grant.partition).second) return false;
      std::set<U> declared;
      for (const auto& row:group.plan.accounts) {
        if (!row.account || !accounts.emplace(grant.tenant,row.account).second) return false;
        declared.insert(row.account);
      }
      if (declared.empty()) return false;
      const auto outside=[&](const auto& row){return !declared.contains(row.account);};
      if (std::ranges::any_of(group.plan.positions,outside)) return false;
      for (const auto& a:group.archives) {
        const auto& scope=a.config.group;
        if (scope.tenant!=grant.tenant || scope.partition!=grant.partition ||
            a.fresh.empty() || !writers.insert(std::filesystem::weakly_canonical(a.fresh)).second)
          return false;
        std::set<U> members;
        for (const auto& p:a.config.partitions) {
          if (p.scope.tenant_id!=grant.tenant) return false;
          members.insert(p.scope.account_id);
        }
        // Missing evidence will freeze this group in resume_daily. Evidence
        // referring to another account invalidates the partition itself.
        if (members!=declared || std::ranges::any_of(a.tariffs,outside) ||
            std::ranges::any_of(a.proof.positions,outside) ||
            std::ranges::any_of(a.proof.orders,outside)) return false;
        for (const auto& row:a.proof.accounts)
          if (row.terms.group!=scope || outside(row.terms)) return false;
        for (auto* end:a.receivers) {
          if (!receivers.insert(end).second) return false;
          const auto cut=end->cut();
          if (!cut || cut->inspection_only || cut->scope.tenant_id!=grant.tenant ||
              !declared.contains(cut->scope.account_id)) return false;
        }
      }
    }
    return true;
  }
public:
  bool blocked() const { return blocked_->load(); }
  const Measurement& reason(Cause c) const { return reasons_.at(std::size_t(c)); }
  const Measurements& measurements() const noexcept { return reasons_; }
  Counts events() const {
    Counts result{};
    for (std::size_t i=0;i<result.size();++i) result[i]=reasons_[i].events;
    return result;
  }
  void telemetry_drops(U total) { drops_=total; }
  U sampled_drops() const noexcept { return previous_drops_; }
  U switches() const { return switches_; }
  U failures() const { return failures_; }
  U warnings() const { return warnings_; }
  bool poll(bool force=false) {
    return poll(force,[this](U segment,const Path& path){return session_.standby(segment,path);});
  }
  template<class Launch>
  bool poll(bool force,Launch launch) {
    const U t=now();
    if (stale(checked_)) *blocked_=true;
    if (!force && (t-heartbeat_.load())/1000000<policy_.sample_ms) return true;
    session_.poll_drains();
    auto m=session_.sample(0,1,t);
    if (!m) { *blocked_=true;return false; }
    if (m->alarm!=Session::Alarm::Healthy || !m->fits_next || m->protecting || pressure_) ++warnings_;
    Counts values{};
    auto set=[&](Cause c,U value) { values[std::size_t(c)]=value; };
    set(Cause::Backlog,m->backlog);
    set(Cause::Writer,m->failed_writers);
    set(Cause::CopyLost,missing_.load());
    const auto& state=m->state;
    set(Cause::Capacity,!m->fits_next || !state.available_slots || !state.remaining_orders ||
                        !state.remaining_quotes || !state.remaining_rows);
    set(Cause::Disk,pressure_.load());
    set(Cause::Protection,m->protecting);
    set(Cause::Isolated,m->alarm==Session::Alarm::Isolated);
    set(Cause::Telemetry,drops_>=previous_drops_ ? drops_-previous_drops_ : drops_);
    previous_drops_=drops_;
    auto windows=session_.windows();
    std::erase_if(trends_,[&](const auto& entry){
      return std::none_of(windows.begin(),windows.end(),
        [&](const auto& w){return w.segment==entry.first;});
    });
    for (const auto& w:windows) {
      auto& a=trends_[w.segment];
      if (!a.since || !w.primary_gap || a.rows!=w.primary_confirmed) {
        a.rows=w.primary_confirmed;a.since=t;
      }
      const bool stalled=w.primary_gap && !w.failed && (t-a.since)/1000000>=policy_.stall_ms;
      if (stalled) ++values[std::size_t(Cause::Stalled)];
      if (w.backup_attempt && !w.backup_failed) ++values[std::size_t(Cause::Standby)];
      if (w.copy_lost) ++values[std::size_t(Cause::CopyLost)];
      if ((!w.failed && (!stalled || (a.tries && (t-a.last_attempt)/1000000<policy_.stall_ms))) ||
          (w.backup_attempt && !w.backup_failed) || a.tries>=policy_.retries || pressure_) continue;
      auto file=dir_/("standby-"+std::to_string(w.segment)+"-"+std::to_string(++a.tries));
      if (launch(w.segment,file)) ++switches_;
      else ++failures_;
      a.last_attempt=t;
    }
    for (std::size_t i=0;i<values.size();++i) reasons_[i].sample(values[i],t);
    auto tickets=session_.audits();
    { std::lock_guard lock(mutex_);tickets_.swap(tickets); }
    heartbeat_=t;
    *blocked_=missing_ || pressure_ || stale(checked_) || stale(t);
    // The worker may latch a loss between our load and store. The sole
    // owner cannot submit again until this poll has returned.
    if (missing_) *blocked_=true;
    return true;
  }
};
}

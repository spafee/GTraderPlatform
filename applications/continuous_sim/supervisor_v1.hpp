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
  using Counts=std::array<U,names.size()>;
  struct Policy {
    U sample_ms=10,silence_ms=5000,stall_ms=200,retries=2,min_disk=64ULL<<20;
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
  std::atomic<bool> pressure_{true};
  std::mutex mutex_;
  Tickets tickets_;
  U switches_{},failures_{},warnings_{},drops_{},previous_drops_{};
  std::array<Measurement,names.size()> reasons_{};
  ServiceThreadV1 worker_;
  static U now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  }
  bool stale(U stamp) const { return (now()-stamp)/1000000>=policy_.silence_ms; }
  void audit() {
    std::error_code ec;
    auto space=std::filesystem::space(dir_,ec);
    bool low=ec || space.available<policy_.min_disk;
    Tickets snapshot;
    { std::lock_guard lock(mutex_);snapshot=tickets_; }
    for (auto& ticket:snapshot)
      if (auto copy=ticket.lock()) (void)copy->check();
    pressure_=low;
    checked_=now();
    if (low || stale(heartbeat_)) *blocked_=true;
  }
public:
  SupervisorV1(Session& s,Path dir):SupervisorV1(s,std::move(dir),Policy{}) {}
  SupervisorV1(Session& s,Path dir,Policy policy):session_(s),dir_(std::move(dir)),policy_(policy) {
    if (!policy.sample_ms || policy.sample_ms>=policy.silence_ms ||
        !session_.attach_guard(blocked_)) throw std::invalid_argument("supervisor");
    heartbeat_=now();
    audit();
    *blocked_=pressure_.load();
    worker_.start([this](const std::atomic<bool>& stop){
      try {
        while (!stop.load()) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
          audit();
        }
      } catch (...) { pressure_=true;*blocked_=true; }
    });
  }
  ~SupervisorV1() { *blocked_=true; }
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
    bool fenced=true;
    for (const auto& a:archives) {
      if (a.receivers.empty() || a.receivers.size()!=a.prior.size()) fenced=false;
      for (std::size_t i=0;i<a.receivers.size();++i) {
        auto venue=a.receivers[i];
        if (!venue || i>=a.prior.size() || (!venue->revoke(a.prior[i]) && !venue->cut())) fenced=false;
      }
    }
    if (!fenced) return {};
    return Session::resume_daily(archives,plan,pool,trusted,channels);
  } catch (...) { return {}; }
  bool blocked() const { return blocked_->load(); }
  const Measurement& reason(Cause c) const { return reasons_.at(std::size_t(c)); }
  Counts events() const {
    Counts result{};
    for (std::size_t i=0;i<result.size();++i) result[i]=reasons_[i].events;
    return result;
  }
  void telemetry_drops(U total) { drops_=total; }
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
    *blocked_=pressure_ || stale(checked_) || stale(t);
    return true;
  }
};
}

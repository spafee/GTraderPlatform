#pragma once
#include <gtrader/contracts/execution_v1.hpp>
#include <algorithm>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <tuple>
namespace gtrader::oms {
// In-memory single-process OMS quantity authority simulator; not durable.
using Side = contracts::Side;
enum class Route : std::uint8_t { External=1, Internal=2 };
enum class Status : std::uint8_t {
  Ok, Replay, Invalid, NotFound, StaleRevision, NoCapacity,
  ReservationExists, ReservationNotFound, PairMismatch, IdempotencyConflict,
  IoError
};
struct Order {
  std::uint64_t tenant{}, id{}, revision{}, account{}, venue{}, instrument{}, lots{};
  Side side{};
};
struct View {
  Order order;
  std::uint64_t external{}, internal{}, executed{}, cancelled{};
  [[nodiscard]] std::uint64_t available() const noexcept {
    return order.lots - external - internal - executed - cancelled;
  }
};
struct ReservationView {
  std::uint64_t order{},revision{},lots{},peer{};
  Route route{};
};
class ReservationLedger {
  using Key=std::pair<std::uint64_t,std::uint64_t>;
  using ScopedKey=std::tuple<std::uint64_t,std::uint64_t,
                             std::uint64_t,std::uint64_t>;
  using Command=std::tuple<std::uint64_t,std::uint64_t,std::uint8_t,
      std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t,
      std::uint64_t,std::uint64_t,std::uint64_t>;
  struct CommandRecord { Command payload; Status first_result; };
  struct Hold {
    std::uint64_t order{},revision{},lots{},peer{};
    Route route{};
    bool cancel_pending{};
    bool cancel_confirmed{};
    std::uint64_t cancelled_lots{};
  };
  struct Fill {
    std::uint64_t buy_res{},sell_res{},buy_exec{},sell_exec{},lots{};
    bool operator==(const Fill&) const = default;
  };
  mutable std::mutex mutex_;
  std::map<Key,View> orders_;
  std::map<Key,Hold> holds_; // persistent tombstone after release
  std::map<Key,Fill> fills_;
  std::map<ScopedKey,std::pair<std::uint64_t,std::uint64_t>> external_fills_;
  std::map<ScopedKey,std::uint64_t> reversed_external_executions_;
  std::map<ScopedKey,std::uint64_t> external_corrections_;
  std::map<Key,CommandRecord> dedup_;
  View* find(std::uint64_t tenant,std::uint64_t id) {
    auto it=orders_.find({tenant,id});
    return it==orders_.end()?nullptr:&it->second;
  }
  std::optional<Status> replay(const Command& cmd) const {
    auto it=dedup_.find({std::get<1>(cmd),std::get<0>(cmd)});
    if(it==dedup_.end()) return std::nullopt;
    if(it->second.payload!=cmd) return Status::IdempotencyConflict;
    return it->second.first_result==Status::Ok?Status::Replay:
      it->second.first_result;
  }
  Status done(const Command& cmd,Status result) {
    if(std::get<0>(cmd)&&std::get<1>(cmd))
      dedup_.emplace(Key{std::get<1>(cmd),std::get<0>(cmd)},
          CommandRecord{cmd,result});
    return result;
  }
public:
  Status add(const Order& o) {
    std::lock_guard lock(mutex_);
    if(!o.tenant||!o.id||!o.revision||!o.account||!o.venue||!o.instrument||
       !o.lots||(o.side!=Side::Buy&&o.side!=Side::Sell)) return Status::Invalid;
    return orders_.emplace(Key{o.tenant,o.id},View{o}).second?
      Status::Ok:Status::IdempotencyConflict;
  }
  Status reserve_external(std::uint64_t command_id,std::uint64_t tenant,
     std::uint64_t order,std::uint64_t revision,std::uint64_t reservation,
     std::uint64_t lots) {
    std::lock_guard lock(mutex_);
    const Command cmd{command_id,tenant,1,order,revision,0,0,reservation,0,lots};
    if(auto old=replay(cmd)) return *old;
    if(!command_id||!tenant||!reservation||!lots) return done(cmd,Status::Invalid);
    auto* o=find(tenant,order);
    if(!o) return done(cmd,Status::NotFound);
    if(o->order.revision!=revision) return done(cmd,Status::StaleRevision);
    if(holds_.contains({tenant,reservation})) return done(cmd,Status::ReservationExists);
    if(o->available()<lots) return done(cmd,Status::NoCapacity);
    o->external+=lots;
    holds_.emplace(Key{tenant,reservation},Hold{order,revision,lots,0,Route::External});
    return done(cmd,Status::Ok);
  }
  // Atomic both-leg hold. Only allocation; NEVER a real trade or compliance approval.
  Status reserve_pair(std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t buy,std::uint64_t buy_revision,
      std::uint64_t sell,std::uint64_t sell_revision,
      std::uint64_t buy_res,std::uint64_t sell_res,std::uint64_t lots) {
    std::lock_guard lock(mutex_);
    const Command cmd{command_id,tenant,2,buy,buy_revision,sell,sell_revision,
                      buy_res,sell_res,lots};
    if(auto old=replay(cmd)) return *old;
    if(!command_id||!tenant||!buy_res||!sell_res||buy_res==sell_res||
       buy==sell||!lots) return done(cmd,Status::Invalid);
    auto* b=find(tenant,buy); auto* s=find(tenant,sell);
    if(!b||!s) return done(cmd,Status::NotFound);
    if(b->order.revision!=buy_revision||s->order.revision!=sell_revision)
      return done(cmd,Status::StaleRevision);
    if(b->order.side!=Side::Buy||s->order.side!=Side::Sell||
       b->order.account==s->order.account||
       b->order.instrument!=s->order.instrument||
       b->order.venue!=s->order.venue) return done(cmd,Status::PairMismatch);
    if(holds_.contains({tenant,buy_res})||holds_.contains({tenant,sell_res}))
      return done(cmd,Status::ReservationExists);
    if(b->available()<lots||s->available()<lots) return done(cmd,Status::NoCapacity);
    b->internal+=lots; s->internal+=lots;
    holds_.emplace(Key{tenant,buy_res},
        Hold{buy,buy_revision,lots,sell_res,Route::Internal});
    holds_.emplace(Key{tenant,sell_res},
        Hold{sell,sell_revision,lots,buy_res,Route::Internal});
    return done(cmd,Status::Ok);
  }
  Status release_external(std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t reservation) {
    std::lock_guard lock(mutex_);
    const Command cmd{command_id,tenant,3,0,0,0,0,reservation,0,0};
    if(auto old=replay(cmd)) return *old;
    if(!command_id||!tenant||!reservation) return done(cmd,Status::Invalid);
    auto it=holds_.find({tenant,reservation});
    if(it==holds_.end()||it->second.route!=Route::External||
       !it->second.lots||it->second.cancel_pending)
      return done(cmd,Status::ReservationNotFound);
    orders_.at({tenant,it->second.order}).external-=it->second.lots;
    it->second.lots=0;
    return done(cmd,Status::Ok);
  }
  Status release_pair(std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t buy_res,std::uint64_t sell_res) {
    std::lock_guard lock(mutex_);
    const Command cmd{command_id,tenant,4,0,0,0,0,buy_res,sell_res,0};
    if(auto old=replay(cmd)) return *old;
    if(!command_id||!tenant||!buy_res||!sell_res||buy_res==sell_res)
      return done(cmd,Status::Invalid);
    auto b=holds_.find({tenant,buy_res}); auto s=holds_.find({tenant,sell_res});
    if(b==holds_.end()||s==holds_.end()||
       b->second.route!=Route::Internal||s->second.route!=Route::Internal||
       b->second.peer!=sell_res||s->second.peer!=buy_res||
       !b->second.lots||b->second.lots!=s->second.lots||
       b->second.cancel_pending||s->second.cancel_pending)
      return done(cmd,Status::ReservationNotFound);
    orders_.at({tenant,b->second.order}).internal-=b->second.lots;
    orders_.at({tenant,s->second.order}).internal-=s->second.lots;
    b->second.lots=0; s->second.lots=0;
    return done(cmd,Status::Ok);
  }
  Status request_cancel_external(std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t reservation) {
    std::lock_guard lock(mutex_);
    const Command cmd{command_id,tenant,9,0,0,0,0,reservation,0,0};
    if(auto old=replay(cmd)) return *old;
    if(!command_id||!tenant||!reservation) return done(cmd,Status::Invalid);
    auto it=holds_.find({tenant,reservation});
    if(it==holds_.end()||it->second.route!=Route::External||!it->second.lots)
      return done(cmd,Status::ReservationNotFound);
    if(it->second.cancel_pending) return done(cmd,Status::Replay);
    it->second.cancel_pending=true;
    return done(cmd,Status::Ok);
  }
  Status apply_external_fill(std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t reservation,std::uint64_t execution_id,std::uint64_t lots,
      std::uint64_t venue=0,std::uint64_t session=0) {
    std::lock_guard lock(mutex_);
    const Command cmd{command_id,tenant,10,venue,session,execution_id,0,reservation,0,lots};
    if(auto old=replay(cmd)) return *old;
    if(!command_id||!tenant||!reservation||!execution_id||!lots||
       (venue==0)!=(session==0))
      return done(cmd,Status::Invalid);
    auto prior=external_fills_.find({tenant,venue,session,execution_id});
    if(prior!=external_fills_.end())
      return done(cmd,prior->second==std::pair{reservation,lots}?
          Status::Replay:Status::IdempotencyConflict);
    if(fills_.contains({tenant,execution_id}))
      return done(cmd,Status::IdempotencyConflict);
    auto it=holds_.find({tenant,reservation});
    if(it==holds_.end()||it->second.route!=Route::External||
       (lots>it->second.lots &&
        lots-it->second.lots>it->second.cancelled_lots))
      return done(cmd,Status::ReservationNotFound);
    auto& view=orders_.at({tenant,it->second.order});
    if (venue && view.order.venue!=venue)
      return done(cmd,Status::IdempotencyConflict);
    const auto from_active=std::min(lots,it->second.lots);
    const auto from_cancelled=lots-from_active;
    it->second.lots-=from_active;
    it->second.cancelled_lots-=from_cancelled;
    view.external-=from_active;
    view.cancelled-=from_cancelled;
    view.executed+=lots;
    external_fills_.emplace(ScopedKey{tenant,venue,session,execution_id},
                            std::pair{reservation,lots});
    return done(cmd,Status::Ok);
  }
  Status reverse_external_fill(std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t execution_id,std::uint64_t correction_id,std::uint64_t lots,
      std::uint64_t venue=0,std::uint64_t session=0) {
    std::lock_guard lock(mutex_);
    const Command cmd{command_id,tenant,12,venue,session,execution_id,correction_id,0,0,lots};
    if (auto old=replay(cmd)) return *old;
    if (!command_id||!tenant||!execution_id||!correction_id||!lots||
        (venue==0)!=(session==0))
      return done(cmd,Status::Invalid);
    if (const auto prior=external_corrections_.find(
            {tenant,venue,session,correction_id});
        prior!=external_corrections_.end()) {
      const auto fill=external_fills_.find({tenant,venue,session,execution_id});
      return done(cmd,prior->second==execution_id &&
                 fill!=external_fills_.end() && fill->second.second==lots
                 ? Status::Replay : Status::IdempotencyConflict);
    }
    if (reversed_external_executions_.contains({tenant,venue,session,execution_id}))
      return done(cmd,Status::IdempotencyConflict);
    const auto fill=external_fills_.find({tenant,venue,session,execution_id});
    if (fill==external_fills_.end() || fill->second.second!=lots)
      return done(cmd,Status::NotFound);
    auto hold=holds_.find({tenant,fill->second.first});
    if (hold==holds_.end() || hold->second.route!=Route::External)
      return done(cmd,Status::ReservationNotFound);
    auto& view=orders_.at({tenant,hold->second.order});
    if (view.executed<lots) return done(cmd,Status::IdempotencyConflict);
    view.executed-=lots;
    if (hold->second.cancel_confirmed) {
      hold->second.cancelled_lots+=lots;
      view.cancelled+=lots;
    } else {
      hold->second.lots+=lots;
      view.external+=lots;
    }
    reversed_external_executions_.emplace(
        ScopedKey{tenant,venue,session,execution_id},correction_id);
    external_corrections_.emplace(
        ScopedKey{tenant,venue,session,correction_id},execution_id);
    return done(cmd,Status::Ok);
  }
  [[nodiscard]] bool external_reverse_recorded(
      std::uint64_t tenant,std::uint64_t execution_id,
      std::uint64_t correction_id,std::uint64_t lots,
      std::uint64_t order_id,std::uint64_t order_revision,
      std::uint64_t account,std::uint64_t venue,
      std::uint64_t instrument,Side side,
      std::uint64_t session=0) const {
    std::lock_guard lock(mutex_);
    const auto scope_venue=session ? venue : 0;
    const auto reversed=reversed_external_executions_.find(
        {tenant,scope_venue,session,execution_id});
    const auto correction=external_corrections_.find(
        {tenant,scope_venue,session,correction_id});
    const auto fill=external_fills_.find(
        {tenant,scope_venue,session,execution_id});
    if (fill==external_fills_.end()) return false;
    const auto hold=holds_.find({tenant,fill->second.first});
    const auto order=orders_.find({tenant,order_id});
    return hold!=holds_.end() && order!=orders_.end() &&
           hold->second.order==order_id &&
           hold->second.revision==order_revision &&
           order->second.order.account==account &&
           order->second.order.venue==venue &&
           order->second.order.instrument==instrument &&
           order->second.order.side==side &&
           reversed!=reversed_external_executions_.end() &&
           correction!=external_corrections_.end() &&
           reversed->second==correction_id &&
           correction->second==execution_id && fill->second.second==lots;
  }
  Status confirm_cancel_external(std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t reservation) {
    std::lock_guard lock(mutex_);
    const Command cmd{command_id,tenant,11,0,0,0,0,reservation,0,0};
    if(auto old=replay(cmd)) return *old;
    if(!command_id||!tenant||!reservation) return done(cmd,Status::Invalid);
    auto it=holds_.find({tenant,reservation});
    if(it==holds_.end()||it->second.route!=Route::External||
       !it->second.cancel_pending) return done(cmd,Status::ReservationNotFound);
    auto& view=orders_.at({tenant,it->second.order});
    view.external-=it->second.lots;
    view.cancelled+=it->second.lots;
    it->second.cancelled_lots=it->second.lots;
    it->second.lots=0;
    it->second.cancel_pending=false;
    it->second.cancel_confirmed=true;
    return done(cmd,Status::Ok);
  }
  // Applies a confirmed two-leg economic fact pair to an existing hold.
  // Call only after both reports reached BusinessApplied in ingress.
  Status apply_pair_fill(std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t buy_res,std::uint64_t sell_res,
      std::uint64_t buy_exec,std::uint64_t sell_exec,std::uint64_t lots) {
    std::lock_guard lock(mutex_);
    const Command cmd{command_id,tenant,6,buy_res,sell_res,buy_exec,sell_exec,0,0,lots};
    if(auto old=replay(cmd)) return *old;
    if(!command_id||!tenant||!buy_res||!sell_res||buy_res==sell_res||
       !buy_exec||!sell_exec||buy_exec==sell_exec||!lots)
      return done(cmd,Status::Invalid);
    const Fill fill{buy_res,sell_res,buy_exec,sell_exec,lots};
    if(external_fills_.contains({tenant,0,0,buy_exec}) ||
       external_fills_.contains({tenant,0,0,sell_exec}))
      return done(cmd,Status::IdempotencyConflict);
    const auto prior_buy=fills_.find({tenant,buy_exec});
    const auto prior_sell=fills_.find({tenant,sell_exec});
    if(prior_buy!=fills_.end()||prior_sell!=fills_.end()) {
      const auto duplicate=prior_buy!=fills_.end()&&prior_sell!=fills_.end()&&
          prior_buy->second==fill&&prior_sell->second==fill;
      return done(cmd,duplicate?Status::Replay:Status::IdempotencyConflict);
    }
    auto buy=holds_.find({tenant,buy_res});
    auto sell=holds_.find({tenant,sell_res});
    if(buy==holds_.end()||sell==holds_.end()||
       buy->second.route!=Route::Internal||sell->second.route!=Route::Internal||
       buy->second.peer!=sell_res||sell->second.peer!=buy_res||
       buy->second.lots<lots||sell->second.lots<lots)
      return done(cmd,Status::ReservationNotFound);
    auto& buy_view=orders_.at({tenant,buy->second.order});
    auto& sell_view=orders_.at({tenant,sell->second.order});
    buy->second.lots-=lots; sell->second.lots-=lots;
    buy_view.internal-=lots; sell_view.internal-=lots;
    buy_view.executed+=lots; sell_view.executed+=lots;
    fills_.emplace(Key{tenant,buy_exec},fill);
    fills_.emplace(Key{tenant,sell_exec},fill);
    return done(cmd,Status::Ok);
  }
  [[nodiscard]] bool pair_fill_recorded(std::uint64_t command_id,
      std::uint64_t tenant,std::uint64_t buy_res,std::uint64_t sell_res,
      std::uint64_t buy_exec,std::uint64_t sell_exec,
      std::uint64_t lots) const {
    std::lock_guard lock(mutex_);
    const Command cmd{command_id,tenant,6,buy_res,sell_res,buy_exec,
                      sell_exec,0,0,lots};
    const Fill fill{buy_res,sell_res,buy_exec,sell_exec,lots};
    const auto buy=fills_.find({tenant,buy_exec});
    const auto sell=fills_.find({tenant,sell_exec});
    return replay(cmd)==Status::Replay && buy!=fills_.end() &&
           sell!=fills_.end() && buy->second==fill && sell->second==fill;
  }
  Status request_cancel_pair(std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t buy_res,std::uint64_t sell_res) {
    std::lock_guard lock(mutex_);
    const Command cmd{command_id,tenant,7,0,0,0,0,buy_res,sell_res,0};
    if(auto old=replay(cmd)) return *old;
    if(!command_id||!tenant||!buy_res||!sell_res||buy_res==sell_res)
      return done(cmd,Status::Invalid);
    auto b=holds_.find({tenant,buy_res}); auto s=holds_.find({tenant,sell_res});
    if(b==holds_.end()||s==holds_.end()||
       b->second.route!=Route::Internal||s->second.route!=Route::Internal||
       b->second.peer!=sell_res||s->second.peer!=buy_res||
       !b->second.lots||b->second.lots!=s->second.lots)
      return done(cmd,Status::ReservationNotFound);
    if(b->second.cancel_pending&&s->second.cancel_pending)
      return done(cmd,Status::Replay);
    if(b->second.cancel_pending||s->second.cancel_pending)
      return done(cmd,Status::PairMismatch);
    b->second.cancel_pending=true;
    s->second.cancel_pending=true;
    return done(cmd,Status::Ok);
  }
  Status confirm_cancel_pair(std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t buy_res,std::uint64_t sell_res) {
    std::lock_guard lock(mutex_);
    const Command cmd{command_id,tenant,8,0,0,0,0,buy_res,sell_res,0};
    if(auto old=replay(cmd)) return *old;
    if(!command_id||!tenant||!buy_res||!sell_res||buy_res==sell_res)
      return done(cmd,Status::Invalid);
    auto b=holds_.find({tenant,buy_res}); auto s=holds_.find({tenant,sell_res});
    if(b==holds_.end()||s==holds_.end()||
       b->second.route!=Route::Internal||s->second.route!=Route::Internal||
       b->second.peer!=sell_res||s->second.peer!=buy_res||
       !b->second.cancel_pending||!s->second.cancel_pending||
       b->second.lots!=s->second.lots)
      return done(cmd,Status::ReservationNotFound);
    auto& buy_view=orders_.at({tenant,b->second.order});
    auto& sell_view=orders_.at({tenant,s->second.order});
    const auto residual=b->second.lots;
    buy_view.internal-=residual; sell_view.internal-=residual;
    buy_view.cancelled+=residual; sell_view.cancelled+=residual;
    b->second.lots=0; s->second.lots=0;
    b->second.cancel_pending=false; s->second.cancel_pending=false;
    return done(cmd,Status::Ok);
  }
  // Only unreserved quantity may be cancelled in this prototype.
  Status cancel_available(std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t order,std::uint64_t revision,std::uint64_t lots) {
    std::lock_guard lock(mutex_);
    const Command cmd{command_id,tenant,5,order,revision,0,0,0,0,lots};
    if(auto old=replay(cmd)) return *old;
    if(!command_id||!tenant||!lots) return done(cmd,Status::Invalid);
    auto* o=find(tenant,order);
    if(!o) return done(cmd,Status::NotFound);
    if(o->order.revision!=revision) return done(cmd,Status::StaleRevision);
    if(o->available()<lots) return done(cmd,Status::NoCapacity);
    o->cancelled+=lots;
    return done(cmd,Status::Ok);
  }
  [[nodiscard]] std::optional<View> snapshot(std::uint64_t tenant,
      std::uint64_t order) const {
    std::lock_guard lock(mutex_);
    auto it=orders_.find({tenant,order});
    if(it==orders_.end()) return std::nullopt;
    return it->second;
  }
  [[nodiscard]] std::optional<ReservationView> snapshot_hold(
      std::uint64_t tenant,std::uint64_t reservation) const {
    std::lock_guard lock(mutex_);
    auto it=holds_.find({tenant,reservation});
    if(it==holds_.end()) return std::nullopt;
    const auto& hold=it->second;
    return ReservationView{hold.order,hold.revision,hold.lots,hold.peer,hold.route};
  }
};
} // namespace gtrader::oms

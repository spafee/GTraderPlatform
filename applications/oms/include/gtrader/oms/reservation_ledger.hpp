#pragma once
#include <gtrader/contracts/execution_v1.hpp>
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
  ReservationExists, ReservationNotFound, PairMismatch, IdempotencyConflict
};
struct Order {
  std::uint64_t tenant{}, id{}, revision{}, account{}, venue{}, instrument{}, lots{};
  Side side{};
};
struct View {
  Order order;
  std::uint64_t external{}, internal{}, cancelled{};
  [[nodiscard]] std::uint64_t available() const noexcept {
    return order.lots - external - internal - cancelled;
  }
};
class ReservationLedger {
  using Key=std::pair<std::uint64_t,std::uint64_t>;
  using Command=std::tuple<std::uint64_t,std::uint64_t,std::uint8_t,
      std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t,
      std::uint64_t,std::uint64_t,std::uint64_t>;
  struct CommandRecord { Command payload; Status first_result; };
  struct Hold { std::uint64_t order{},revision{},lots{},peer{}; Route route{}; };
  mutable std::mutex mutex_;
  std::map<Key,View> orders_;
  std::map<Key,Hold> holds_; // persistent tombstone after release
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
       !it->second.lots) return done(cmd,Status::ReservationNotFound);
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
       !b->second.lots||b->second.lots!=s->second.lots)
      return done(cmd,Status::ReservationNotFound);
    orders_.at({tenant,b->second.order}).internal-=b->second.lots;
    orders_.at({tenant,s->second.order}).internal-=s->second.lots;
    b->second.lots=0; s->second.lots=0;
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
};
} // namespace gtrader::oms

#pragma once
#include <gtrader/contracts/execution_v1.hpp>
#include <gtrader/contracts/execution_correction_v2.hpp>
#include <gtrader/contracts/external_cancel_v1.hpp>
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <tuple>
#include <vector>
namespace gtrader::oms {
// In-memory single-process OMS quantity authority simulator; not durable.
using Side = contracts::Side;
enum class Route : std::uint8_t { External=1, Internal=2 };
enum class ExternalRouteKindV1 : std::uint8_t { Gro1=1, Gro2=2 };
struct ExternalRouteChoiceV1 {
  ExternalRouteKindV1 kind{ExternalRouteKindV1::Gro1};
  std::uint64_t plan_id{};
  bool operator==(const ExternalRouteChoiceV1&) const = default;
};
struct ScopedExternalRouteChoiceV1 {
  std::uint64_t tenant{},reservation{};
  ExternalRouteChoiceV1 choice{};
  bool operator==(const ScopedExternalRouteChoiceV1&) const = default;
};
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
  bool cancel_pending{},cancel_confirmed{};
  std::uint64_t cancelled_lots{},cancel_request_id{};
};
class ReservationLedger {
  friend class DurableReservationLedger;
  using Key=std::pair<std::uint64_t,std::uint64_t>;
  using ScopedKey=std::tuple<std::uint64_t,std::uint64_t,
                             std::uint64_t,std::uint64_t>;
  using CancelEventKey=std::tuple<std::uint64_t,std::uint64_t,
                                  std::uint64_t,std::uint64_t>;
  using Command=std::tuple<std::uint64_t,std::uint64_t,std::uint8_t,
      std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t,
      std::uint64_t,std::uint64_t,std::uint64_t>;
  struct CommandRecord { Command payload; Status first_result; };
  using ReplaceCommand=std::array<std::uint64_t,15>;
  struct ReplaceCommandRecord { ReplaceCommand payload; Status first_result; };
  using CancelCommand=std::array<std::uint64_t,20>;
  struct CancelCommandRecord { CancelCommand payload; Status first_result; };
  struct Hold {
    std::uint64_t order{},revision{},lots{},peer{};
    Route route{};
    bool cancel_pending{};
    bool cancel_confirmed{};
    std::uint64_t cancelled_lots{};
    std::uint64_t cancel_request_id{};
  };
  struct Fill {
    std::uint64_t buy_res{},sell_res{},buy_exec{},sell_exec{},lots{};
    bool operator==(const Fill&) const = default;
  };
  mutable std::mutex mutex_;
  std::map<Key,View> orders_;
  std::map<Key,Hold> holds_; // persistent tombstone after release
  std::map<Key,ExternalRouteChoiceV1> external_route_choices_;
  std::map<Key,Fill> fills_;
  std::map<ScopedKey,std::pair<std::uint64_t,std::uint64_t>> external_fills_;
  std::map<ScopedKey,std::uint64_t> reversed_external_executions_;
  std::map<ScopedKey,std::uint64_t> external_corrections_;
  std::map<ScopedKey,ReplaceCommand> external_replacements_;
  std::map<ScopedKey,ReplaceCommandRecord> replacement_attempts_;
  std::map<ScopedKey,std::uint64_t> replaced_external_executions_;
  std::map<Key,CommandRecord> dedup_;
  std::map<Key,ReplaceCommandRecord> replace_dedup_;
  std::map<Key,CancelCommandRecord> cancel_dedup_;
  std::map<ScopedKey,CancelCommand> cancel_acks_;
  std::map<CancelEventKey,CancelCommand> cancel_events_;
  [[nodiscard]] bool external_reservation_matches_order(
      std::uint64_t tenant,std::uint64_t reservation,
      std::uint64_t order_id,std::uint64_t revision,std::uint64_t account,
      std::uint64_t venue,std::uint64_t instrument,Side side) const {
    const auto hold=holds_.find({tenant,reservation});
    const auto order=orders_.find({tenant,order_id});
    return hold!=holds_.end() && order!=orders_.end() &&
           hold->second.route==Route::External &&
           hold->second.order==order_id && hold->second.revision==revision &&
           order->second.order.account==account &&
           order->second.order.venue==venue &&
           order->second.order.instrument==instrument &&
           order->second.order.side==side;
  }
  View* find(std::uint64_t tenant,std::uint64_t id) {
    auto it=orders_.find({tenant,id});
    return it==orders_.end()?nullptr:&it->second;
  }
  std::optional<Status> replay(const Command& cmd) const {
    if (replace_dedup_.contains({std::get<1>(cmd),std::get<0>(cmd)}) ||
        cancel_dedup_.contains({std::get<1>(cmd),std::get<0>(cmd)}))
      return Status::IdempotencyConflict;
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
  Status done_replace(const ReplaceCommand& cmd,Status result) {
    if (cmd[0] && cmd[1])
      replace_dedup_.emplace(Key{cmd[1],cmd[0]},
                             ReplaceCommandRecord{cmd,result});
    if (cmd[0] && cmd[1] && cmd[2] && cmd[3] && cmd[5])
      replacement_attempts_.emplace(
          ScopedKey{cmd[1],cmd[2],cmd[3],cmd[5]},
          ReplaceCommandRecord{cmd,result});
    return result;
  }
  static CancelCommand cancel_command(std::uint64_t command_id,
      const contracts::ExternalCancelConfirmedV1& fact) {
    const auto& e=fact.envelope;
    return {command_id,e.event_id,e.tenant_id,e.partition_key,
        e.producer_id,e.producer_sequence,e.correlation_id,e.causation_id,
        e.schema_version,fact.venue_id,fact.venue_session_id,
        fact.cancel_ack_id,fact.cancel_request_id,fact.account_id,
        fact.order_id,fact.order_revision,fact.reservation_id,
        fact.instrument_id,static_cast<std::uint64_t>(fact.side),
        fact.cancelled_lots};
  }
  Status done_cancel(const CancelCommand& cmd,Status result) {
    if (cmd[0] && cmd[2])
      cancel_dedup_.emplace(Key{cmd[2],cmd[0]},
                            CancelCommandRecord{cmd,result});
    return result;
  }
  Status apply_external_fill_impl(std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t reservation,std::uint64_t execution_id,std::uint64_t lots,
      std::uint64_t venue,std::uint64_t session,bool legacy_collision) {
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
    if((legacy_collision || !venue) && fills_.contains({tenant,execution_id}))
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
  Status reserve_crossing_external(std::uint64_t command_id,
      std::uint64_t tenant,std::uint64_t order,std::uint64_t revision,
      std::uint64_t reservation,std::uint64_t lots,
      ExternalRouteKindV1 kind,std::uint64_t plan_id) {
    if (kind!=ExternalRouteKindV1::Gro1) return Status::Invalid;
    return replay_crossing_external(command_id,tenant,order,revision,reservation,lots,kind,plan_id);
  }
private:
  // Only journal replay may reconstruct a retired choice. It cannot authorize a send.
  Status replay_crossing_external(std::uint64_t command_id,
      std::uint64_t tenant,std::uint64_t order,std::uint64_t revision,
      std::uint64_t reservation,std::uint64_t lots,
      ExternalRouteKindV1 kind,std::uint64_t plan_id) {
    std::lock_guard lock(mutex_);
    const Command cmd{command_id,tenant,19,order,revision,
        static_cast<std::uint64_t>(kind),plan_id,reservation,0,lots};
    if (auto old=replay(cmd)) return *old;
    if (!command_id || !tenant || !reservation || !lots || !plan_id ||
        (kind!=ExternalRouteKindV1::Gro1 &&
         kind!=ExternalRouteKindV1::Gro2)) return done(cmd,Status::Invalid);
    auto* o=find(tenant,order);
    if (!o) return done(cmd,Status::NotFound);
    if (o->order.revision!=revision) return done(cmd,Status::StaleRevision);
    if (holds_.contains({tenant,reservation}) ||
        external_route_choices_.contains({tenant,reservation}))
      return done(cmd,Status::ReservationExists);
    if (o->available()<lots) return done(cmd,Status::NoCapacity);
    o->external+=lots;
    holds_.emplace(Key{tenant,reservation},
                   Hold{order,revision,lots,0,Route::External});
    external_route_choices_.emplace(Key{tenant,reservation},
                                    ExternalRouteChoiceV1{kind,plan_id});
    return done(cmd,Status::Ok);
  }
public:
  [[nodiscard]] std::optional<ExternalRouteChoiceV1> external_route_choice(
      std::uint64_t tenant,std::uint64_t reservation) const {
    std::lock_guard lock(mutex_);
    const auto found=external_route_choices_.find({tenant,reservation});
    return found==external_route_choices_.end() ? std::nullopt :
                                                 std::optional{found->second};
  }
  [[nodiscard]] std::vector<ScopedExternalRouteChoiceV1>
  crossing_external_choices() const {
    std::lock_guard lock(mutex_);
    std::vector<ScopedExternalRouteChoiceV1> result;
    result.reserve(external_route_choices_.size());
    for (const auto& [key,choice]:external_route_choices_)
      result.push_back({key.first,key.second,choice});
    return result;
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
    it->second.cancel_request_id=command_id;
    return done(cmd,Status::Ok);
  }
  Status apply_external_fill(std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t reservation,std::uint64_t execution_id,std::uint64_t lots,
      std::uint64_t venue=0,std::uint64_t session=0) {
    return apply_external_fill_impl(command_id,tenant,reservation,execution_id,
                                    lots,venue,session,false);
  }
private:
  // Preserve the old type-14 first result when replaying an OMJ1 journal.
  Status apply_external_fill_legacy_replay(std::uint64_t command_id,
      std::uint64_t tenant,std::uint64_t reservation,std::uint64_t execution_id,
      std::uint64_t lots,
      std::uint64_t venue,std::uint64_t session) {
    return apply_external_fill_impl(command_id,tenant,reservation,execution_id,
                                    lots,venue,session,true);
  }
public:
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
    if (external_replacements_.contains(
            {tenant,venue,session,correction_id}) ||
        replacement_attempts_.contains(
            {tenant,venue,session,correction_id}) ||
        replaced_external_executions_.contains(
            {tenant,venue,session,execution_id}))
      return done(cmd,Status::IdempotencyConflict);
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
  Status replace_external_fill_v2(
      std::uint64_t command_id,std::uint64_t tenant,std::uint64_t venue,
      std::uint64_t session,std::uint64_t execution_id,
      std::uint64_t correction_id,std::uint64_t original_lots,
      std::int64_t original_price_ticks,
      const contracts::ReplacementTradeV2& replacement) {
    std::lock_guard lock(mutex_);
    const ReplaceCommand cmd{command_id,tenant,venue,session,execution_id,
        correction_id,original_lots,replacement.quantity_lots,
        replacement.account_id,replacement.instrument_id,replacement.order_id,
        replacement.order_revision,static_cast<std::uint64_t>(replacement.side),
        static_cast<std::uint64_t>(original_price_ticks),
        static_cast<std::uint64_t>(replacement.price_ticks)};
    if (const auto old=replace_dedup_.find({tenant,command_id});
        old!=replace_dedup_.end())
      return old->second.payload==cmd
          ? (old->second.first_result==Status::Ok ? Status::Replay :
             old->second.first_result) : Status::IdempotencyConflict;
    if (dedup_.contains({tenant,command_id}) ||
        cancel_dedup_.contains({tenant,command_id}))
      return Status::IdempotencyConflict;
    if (const auto prior=replacement_attempts_.find(
            {tenant,venue,session,correction_id});
        prior!=replacement_attempts_.end())
      return done_replace(cmd,
          std::equal(prior->second.payload.begin()+1,
                     prior->second.payload.end(),cmd.begin()+1)
              ? (prior->second.first_result==Status::Ok ? Status::Replay :
                 prior->second.first_result)
              : Status::IdempotencyConflict);
    if (!command_id || !tenant || !venue || !session || !execution_id ||
        !correction_id || !original_lots || !replacement.quantity_lots ||
        !replacement.account_id || !replacement.instrument_id ||
        !replacement.order_id || !replacement.order_revision ||
        (replacement.side!=Side::Buy && replacement.side!=Side::Sell) ||
        original_price_ticks<=0 || replacement.price_ticks<=0)
      return done_replace(cmd,Status::Invalid);
    const ScopedKey correction_key{tenant,venue,session,correction_id};
    if (external_corrections_.contains(correction_key) ||
        replaced_external_executions_.contains(
            {tenant,venue,session,execution_id}) ||
        reversed_external_executions_.contains(
            {tenant,venue,session,execution_id}))
      return done_replace(cmd,Status::IdempotencyConflict);
    auto fill=external_fills_.find({tenant,venue,session,execution_id});
    if (fill==external_fills_.end() || fill->second.second!=original_lots)
      return done_replace(cmd,Status::NotFound);
    auto hold=holds_.find({tenant,fill->second.first});
    if (hold==holds_.end() || hold->second.route!=Route::External)
      return done_replace(cmd,Status::ReservationNotFound);
    auto& view=orders_.at({tenant,hold->second.order});
    if (view.order.id!=replacement.order_id ||
        view.order.revision!=replacement.order_revision ||
        view.order.account!=replacement.account_id ||
        view.order.instrument!=replacement.instrument_id ||
        view.order.venue!=venue || view.order.side!=replacement.side ||
        hold->second.revision!=replacement.order_revision)
      return done_replace(cmd,Status::IdempotencyConflict);
    if (replacement.quantity_lots>original_lots) {
      const auto increase=replacement.quantity_lots-original_lots;
      if (increase>hold->second.lots &&
          increase-hold->second.lots>hold->second.cancelled_lots)
        return done_replace(cmd,Status::NoCapacity);
      const auto from_active=std::min(increase,hold->second.lots);
      const auto from_cancelled=increase-from_active;
      hold->second.lots-=from_active;
      hold->second.cancelled_lots-=from_cancelled;
      view.external-=from_active;
      view.cancelled-=from_cancelled;
      view.executed+=increase;
    } else {
      const auto decrease=original_lots-replacement.quantity_lots;
      if (view.executed<decrease)
        return done_replace(cmd,Status::IdempotencyConflict);
      view.executed-=decrease;
      if (hold->second.cancel_confirmed) {
        hold->second.cancelled_lots+=decrease;
        view.cancelled+=decrease;
      } else {
        hold->second.lots+=decrease;
        view.external+=decrease;
      }
    }
    fill->second.second=replacement.quantity_lots;
    external_replacements_.emplace(correction_key,cmd);
    replaced_external_executions_.emplace(
        ScopedKey{tenant,venue,session,execution_id},correction_id);
    return done_replace(cmd,Status::Ok);
  }
  [[nodiscard]] bool external_replacement_recorded(
      std::uint64_t command_id,std::uint64_t tenant,std::uint64_t venue,
      std::uint64_t session,std::uint64_t execution_id,
      std::uint64_t correction_id,std::uint64_t original_lots,
      std::int64_t original_price_ticks,
      const contracts::ReplacementTradeV2& replacement) const {
    std::lock_guard lock(mutex_);
    const ReplaceCommand cmd{command_id,tenant,venue,session,execution_id,
        correction_id,original_lots,replacement.quantity_lots,
        replacement.account_id,replacement.instrument_id,replacement.order_id,
        replacement.order_revision,static_cast<std::uint64_t>(replacement.side),
        static_cast<std::uint64_t>(original_price_ticks),
        static_cast<std::uint64_t>(replacement.price_ticks)};
    const auto stored=external_replacements_.find(
        {tenant,venue,session,correction_id});
    const auto fill=external_fills_.find(
        {tenant,venue,session,execution_id});
    if (stored==external_replacements_.end() || stored->second!=cmd ||
        fill==external_fills_.end() ||
        fill->second.second!=replacement.quantity_lots) return false;
    const auto hold=holds_.find({tenant,fill->second.first});
    const auto order=orders_.find({tenant,replacement.order_id});
    return hold!=holds_.end() && order!=orders_.end() &&
           hold->second.order==replacement.order_id &&
           hold->second.revision==replacement.order_revision &&
           order->second.order.account==replacement.account_id &&
           order->second.order.instrument==replacement.instrument_id &&
           order->second.order.venue==venue &&
           order->second.order.side==replacement.side;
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
    return external_reservation_matches_order(tenant,fill->second.first,
               order_id,order_revision,account,venue,instrument,side) &&
           reversed!=reversed_external_executions_.end() &&
           correction!=external_corrections_.end() &&
           reversed->second==correction_id &&
           correction->second==execution_id && fill->second.second==lots;
  }
  [[nodiscard]] bool external_reverse_command_recorded(
      std::uint64_t command_id,std::uint64_t tenant,
      std::uint64_t venue,std::uint64_t session,
      std::uint64_t execution_id,std::uint64_t correction_id,
      std::uint64_t lots) const {
    std::lock_guard lock(mutex_);
    const Command expected{command_id,tenant,12,venue,session,
        execution_id,correction_id,0,0,lots};
    const auto found=dedup_.find({tenant,command_id});
    return found!=dedup_.end() && found->second.payload==expected &&
           found->second.first_result==Status::Ok;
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
  Status confirm_cancel_external_v2(std::uint64_t command_id,
      const contracts::ExternalCancelConfirmedV1& fact) {
    std::lock_guard lock(mutex_);
    const auto cmd=cancel_command(command_id,fact);
    const Key key{fact.envelope.tenant_id,command_id};
    if (const auto old=cancel_dedup_.find(key);old!=cancel_dedup_.end())
      return old->second.payload==cmd
          ? (old->second.first_result==Status::Ok ? Status::Replay :
             old->second.first_result) : Status::IdempotencyConflict;
    if (dedup_.contains(key) || replace_dedup_.contains(key))
      return Status::IdempotencyConflict;
    if (!command_id || !fact.valid()) return done_cancel(cmd,Status::Invalid);
    const ScopedKey ack_key{fact.envelope.tenant_id,fact.venue_id,
                            fact.venue_session_id,fact.cancel_ack_id};
    const CancelEventKey event_key{fact.envelope.tenant_id,
        fact.envelope.producer_id,fact.envelope.partition_key,
        fact.envelope.event_id};
    const auto same_fact=[&cmd](const CancelCommand& old) {
      return std::equal(old.begin()+1,old.end(),cmd.begin()+1);
    };
    if (const auto old=cancel_acks_.find(ack_key);old!=cancel_acks_.end())
      return done_cancel(cmd,same_fact(old->second) ? Status::Replay :
                                                      Status::IdempotencyConflict);
    if (const auto old=cancel_events_.find(event_key);
        old!=cancel_events_.end())
      return done_cancel(cmd,same_fact(old->second) ? Status::Replay :
                                                      Status::IdempotencyConflict);
    auto it=holds_.find({fact.envelope.tenant_id,fact.reservation_id});
    if (it==holds_.end() || it->second.route!=Route::External ||
        !it->second.cancel_pending)
      return done_cancel(cmd,Status::ReservationNotFound);
    const auto order=orders_.find({fact.envelope.tenant_id,it->second.order});
    if (order==orders_.end() || it->second.order!=fact.order_id ||
        it->second.revision!=fact.order_revision ||
        it->second.cancel_request_id!=fact.cancel_request_id ||
        order->second.order.account!=fact.account_id ||
        order->second.order.venue!=fact.venue_id ||
        order->second.order.instrument!=fact.instrument_id ||
        order->second.order.side!=fact.side)
      return done_cancel(cmd,Status::IdempotencyConflict);
    if (it->second.lots!=fact.cancelled_lots)
      return done_cancel(cmd,Status::StaleRevision);
    auto& view=order->second;
    view.external-=it->second.lots;
    view.cancelled+=it->second.lots;
    it->second.cancelled_lots=it->second.lots;
    it->second.lots=0;
    it->second.cancel_pending=false;
    it->second.cancel_confirmed=true;
    cancel_acks_.emplace(ack_key,cmd);
    cancel_events_.emplace(event_key,cmd);
    return done_cancel(cmd,Status::Ok);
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
    return ReservationView{hold.order,hold.revision,hold.lots,hold.peer,
        hold.route,hold.cancel_pending,hold.cancel_confirmed,
        hold.cancelled_lots,hold.cancel_request_id};
  }
  [[nodiscard]] bool crossing_route_progress_matches(
      std::uint64_t tenant,std::uint64_t reservation,std::uint64_t order,
      std::uint64_t revision,std::uint64_t account,std::uint64_t venue,
      std::uint64_t instrument,Side side,std::uint64_t initial_lots) const {
    std::lock_guard lock(mutex_);
    const auto held=holds_.find({tenant,reservation});
    const auto ordered=orders_.find({tenant,order});
    if (!initial_lots || held==holds_.end() || ordered==orders_.end() ||
        held->second.route!=Route::External ||
        held->second.order!=order || held->second.revision!=revision ||
        ordered->second.order.revision!=revision ||
        ordered->second.order.account!=account ||
        ordered->second.order.venue!=venue ||
        ordered->second.order.instrument!=instrument ||
        ordered->second.order.side!=side ||
        held->second.lots>initial_lots ||
        held->second.cancelled_lots>initial_lots-held->second.lots)
      return false;
    std::uint64_t accounted=held->second.lots+
        held->second.cancelled_lots;
    for (const auto& [key,fill]:external_fills_) {
      if (std::get<0>(key)!=tenant || fill.first!=reservation) continue;
      if (reversed_external_executions_.contains(key)) continue;
      if (fill.second>initial_lots-accounted) return false;
      accounted+=fill.second;
    }
    return accounted==initial_lots;
  }
  [[nodiscard]] bool external_fill_recorded(
      std::uint64_t tenant,std::uint64_t venue,
      std::uint64_t session,std::uint64_t execution_id,
      std::uint64_t reservation,std::uint64_t lots) const {
    std::lock_guard lock(mutex_);
    const auto found=external_fills_.find(
        {tenant,venue,session,execution_id});
    return found!=external_fills_.end() &&
           found->second==std::pair{reservation,lots};
  }
  // nullopt means the scoped identity exists with a different payload.
  [[nodiscard]] std::optional<bool> external_fill_match(
      std::uint64_t tenant,std::uint64_t venue,
      std::uint64_t session,std::uint64_t execution_id,
      std::uint64_t reservation,std::uint64_t lots) const {
    std::lock_guard lock(mutex_);
    const auto found=external_fills_.find(
        {tenant,venue,session,execution_id});
    if (found==external_fills_.end()) return false;
    if (found->second!=std::pair{reservation,lots}) return std::nullopt;
    return true;
  }
  // An absent scoped fill has no order binding to inspect.
  [[nodiscard]] std::optional<bool> external_fill_order_match(
      std::uint64_t tenant,std::uint64_t venue,std::uint64_t session,
      std::uint64_t execution_id,std::uint64_t order_id,
      std::uint64_t revision,std::uint64_t account,
      std::uint64_t instrument,Side side) const {
    std::lock_guard lock(mutex_);
    const auto fill=external_fills_.find({tenant,venue,session,execution_id});
    if (fill==external_fills_.end()) return std::nullopt;
    return external_reservation_matches_order(tenant,fill->second.first,
        order_id,revision,account,venue,instrument,side);
  }
  [[nodiscard]] bool command_id_used(std::uint64_t tenant,
      std::uint64_t command_id) const {
    std::lock_guard lock(mutex_);
    return dedup_.contains({tenant,command_id}) ||
           replace_dedup_.contains({tenant,command_id}) ||
           cancel_dedup_.contains({tenant,command_id});
  }
  [[nodiscard]] bool command_matches_external_cancel(
      std::uint64_t command_id,
      const contracts::ExternalCancelConfirmedV1& fact) const {
    std::lock_guard lock(mutex_);
    const auto old=cancel_dedup_.find({fact.envelope.tenant_id,command_id});
    return old!=cancel_dedup_.end() &&
           old->second.payload==cancel_command(command_id,fact) &&
           old->second.first_result==Status::Ok;
  }
  [[nodiscard]] bool command_matches_external_fill(
      std::uint64_t tenant,std::uint64_t command_id,
      std::uint64_t venue,std::uint64_t session,
      std::uint64_t reservation,std::uint64_t execution_id,
      std::uint64_t lots) const {
    std::lock_guard lock(mutex_);
    const auto found=dedup_.find({tenant,command_id});
    return found!=dedup_.end() &&
           found->second.payload==Command{command_id,tenant,10,venue,
               session,execution_id,0,reservation,0,lots} &&
           (found->second.first_result==Status::Ok ||
            found->second.first_result==Status::Replay);
  }
};
} // namespace gtrader::oms

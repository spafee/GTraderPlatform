#pragma once

#include <gtrader/ems/route_plan_v1.hpp>

#include <array>
#include <cstddef>
#include <bit>
#include <cstdint>
#include <span>

namespace gtrader::execution_projection {

// One normal trading day per memory owner. Order identities and the
// independent upper bound on individual fill events are separate budgets.
inline constexpr std::size_t default_daily_order_slots_v1=500000;
// Addressability guards only. Each protected generation may coexist with
// its retained predecessor; include room for all fixed per-order records.
inline constexpr std::size_t maximum_daily_order_slots_v1=PTRDIFF_MAX/(2*sizeof(ems::RoutePlanV1));
inline constexpr std::size_t maximum_generation_lots_v1=PTRDIFF_MAX/(2*sizeof(ems::RoutePlanV1));

struct MemoryScopeV1 {
  std::uint64_t tenant_id{},account_id{},venue_id{},instrument_id{},
      venue_session_id{},producer_id{},partition_key{},epoch{},trading_day{},
      book_id{},feed_id{},feed_partition{},feed_epoch{};
  bool operator==(const MemoryScopeV1&) const =default;
};

enum class MemoryRouteKindV1 : std::uint8_t {
  Submit=1,Accepted,Fill,CancelRequest,Cancelled,Rejected
};

// Volatile admission evidence, never part of a stored fact. All instants
// belong to the same trusted simulation clock. Forward the original budget
// unchanged across hops. Cold replay has no authority to mint a new one.
struct MemoryDispatchTimeV1 {
  std::uint64_t exchange_ns{},receive_ns{},evaluated_ns{},max_age_ns{};
  [[nodiscard]] constexpr bool fresh(std::uint64_t now_ns,
                                      std::uint64_t barrier_ns) const noexcept {
    return exchange_ns && max_age_ns && exchange_ns>=barrier_ns && receive_ns>barrier_ns &&
           exchange_ns<=receive_ns && receive_ns<=evaluated_ns && evaluated_ns<=now_ns &&
           now_ns-exchange_ns<=max_age_ns;
  }
};

// A normalized simulation fact. Local requests have no source sequence.
// Delivery order belongs to the sidecar and never grants send authority.
struct MemoryRouteFactV1 {
  std::uint64_t delivery_sequence{};
  MemoryRouteKindV1 kind{};
  ems::RoutePlanV1 plan{};
  std::uint64_t quote_sequence{},source_sequence{},event_id{},execution_id{},
      cancel_request_id{},lots{};
  std::int64_t price_ticks{};
  bool operator==(const MemoryRouteFactV1&) const =default;
};

// Canonical logical fields shared by the sidecar and offline replay.
// Wire framing and validation of the business context remain separate.
using MemoryRouteWordsV1=std::array<std::uint64_t,23>;
constexpr MemoryRouteWordsV1 memory_route_words_v1(const MemoryRouteFactV1& f) {
  using Word=std::uint64_t;
  const auto& p=f.plan;
  return {f.delivery_sequence,static_cast<Word>(f.kind),
      p.plan_id,p.intent_id,p.tenant_id,p.account_id,p.order_id,p.order_revision,
      p.reservation_id,p.venue_id,p.instrument_id,p.lots,p.risk_token,
      static_cast<Word>(p.side),std::bit_cast<Word>(p.limit_price_ticks),
      p.expected_venue_session_id,f.quote_sequence,f.source_sequence,f.event_id,
      f.execution_id,f.cancel_request_id,f.lots,std::bit_cast<Word>(f.price_ticks)};
}

inline MemoryRouteFactV1 memory_route_from_words_v1(std::span<const std::uint64_t,23> fields) {
  std::size_t next=0;
  const auto word=[&] { return fields[next++]; };
  return {word(),static_cast<MemoryRouteKindV1>(word()),
      {word(),word(),word(),word(),word(),word(),word(),word(),word(),word(),
       word(),static_cast<contracts::Side>(word()),std::bit_cast<std::int64_t>(word()),word()},
      word(),word(),word(),word(),word(),word(),std::bit_cast<std::int64_t>(word())};
}

// Shape and scope only. The caller must prove provenance, sequence coverage
// and the business relationship to the outstanding order.
[[nodiscard]] inline bool valid_memory_route_fact_v1(
    const MemoryRouteFactV1& f,const MemoryScopeV1& scope,
    std::uint64_t delivery,std::uint64_t external) noexcept {
  using Kind=MemoryRouteKindV1;
  const auto& p=f.plan;
  if (f.delivery_sequence!=delivery || !f.quote_sequence || !f.event_id ||
      !p.plan_id || !p.intent_id || !p.order_id || !p.order_revision ||
      !p.reservation_id || !p.lots || !p.risk_token || p.limit_price_ticks<=0 ||
      (p.side!=contracts::Side::Buy && p.side!=contracts::Side::Sell) ||
      p.tenant_id!=scope.tenant_id || p.account_id!=scope.account_id ||
      p.venue_id!=scope.venue_id || p.instrument_id!=scope.instrument_id ||
      p.expected_venue_session_id!=scope.venue_session_id ||
      f.lots>p.lots || (f.kind!=Kind::Fill && (f.execution_id || f.price_ticks)))
    return false;
  if (f.kind==Kind::Submit)
    return !f.source_sequence && !f.cancel_request_id && f.lots==p.lots;
  if (f.kind==Kind::CancelRequest)
    return !f.source_sequence && !f.lots && f.cancel_request_id==f.event_id;
  if (f.source_sequence<2 || f.source_sequence!=external) return false;
  if (f.kind==Kind::Cancelled) return f.cancel_request_id && f.lots;
  if (f.cancel_request_id) return false;
  if (f.kind==Kind::Fill)
    return f.execution_id && f.lots &&
        contracts::within_positive_limit_v1(p.side,p.limit_price_ticks,f.price_ticks);
  return (f.kind==Kind::Accepted || f.kind==Kind::Rejected) && !f.lots;
}

} // namespace gtrader::execution_projection

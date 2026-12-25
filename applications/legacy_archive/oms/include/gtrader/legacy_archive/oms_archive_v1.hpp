#pragma once
#include <gtrader/oms/durable_reservation_ledger.hpp>

namespace gtrader::oms {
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

// OMJ1 v9 is evidence only. Only the journal constructor can restore a hold.
// No archive state or route tags are needed by the in-memory ledger.
class OmsArchiveV1 {
  friend class DurableReservationLedger;
  using Key=ReservationLedger::Key;
  std::map<Key,ExternalRouteChoiceV1> choices_;

  Status replay(ReservationLedger& ledger,
                const DurableReservationLedger::Arguments& a) {
    const auto id=a[0],tenant=a[1],order=a[2],revision=a[3];
    const auto reservation=a[4],lots=a[5],plan=a[7];
    const auto kind=static_cast<ExternalRouteKindV1>(a[6]);
    const ReservationLedger::Command cmd{id,tenant,type,order,revision,
                                         a[6],plan,reservation,0,lots};
    if (auto old=ledger.replay(cmd)) return *old;
    if (!id || !tenant || !reservation || !lots || !plan ||
        (kind!=ExternalRouteKindV1::Gro1 && kind!=ExternalRouteKindV1::Gro2))
      return ledger.done(cmd,Status::Invalid);
    auto* o=ledger.find(tenant,order);
    if (!o) return ledger.done(cmd,Status::NotFound);
    if (o->order.revision!=revision) return ledger.done(cmd,Status::StaleRevision);
    const Key key{tenant,reservation};
    if (ledger.holds_.contains(key) || choices_.contains(key))
      return ledger.done(cmd,Status::ReservationExists);
    if (o->available()<lots) return ledger.done(cmd,Status::NoCapacity);
    o->external+=lots;
    ledger.holds_.emplace(key,ReservationLedger::Hold{order,revision,lots,0,Route::External});
    choices_.emplace(key,ExternalRouteChoiceV1{kind,plan});
    return ledger.done(cmd,Status::Ok);
  }

public:
  static constexpr std::array kinds{ExternalRouteKindV1::Gro1,ExternalRouteKindV1::Gro2};
  static constexpr std::uint16_t version=9;
  static constexpr std::uint8_t type=19;
  // Compatibility callers always fail before any allocation or journal write.
  static Status reserve_crossing_external(const DurableReservationLedger&,
      std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t,
      std::uint64_t,ExternalRouteKindV1,std::uint64_t) noexcept {
    return Status::Invalid;
  }
  [[nodiscard]] static std::optional<ExternalRouteChoiceV1> external_route_choice(
      const DurableReservationLedger& oms,std::uint64_t tenant,std::uint64_t reservation) {
    std::lock_guard lock(oms.operation_mutex_);
    if (!oms.healthy_ || !oms.archive_) return std::nullopt;
    const auto& choices=oms.archive_->choices_;
    const auto found=choices.find({tenant,reservation});
    return found==choices.end() ? std::nullopt : std::optional{found->second};
  }
  [[nodiscard]] static std::optional<std::vector<ScopedExternalRouteChoiceV1>>
  crossing_external_choices(const DurableReservationLedger& oms) {
    std::lock_guard lock(oms.operation_mutex_);
    if (!oms.healthy_) return std::nullopt;
    std::vector<ScopedExternalRouteChoiceV1> result;
    if (!oms.archive_) return result;
    result.reserve(oms.archive_->choices_.size());
    for (const auto& [key,choice]:oms.archive_->choices_)
      result.push_back({key.first,key.second,choice});
    return result;
  }
};
} // namespace gtrader::oms

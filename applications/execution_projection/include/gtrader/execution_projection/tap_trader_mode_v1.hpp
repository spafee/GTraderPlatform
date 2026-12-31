#pragma once
#include <gtrader/execution_projection/counter_position_risk_v1.hpp>
#include <atomic>

namespace gtrader::execution_projection::counter {

// The authenticated caller supplies the tenant and business trader identity.
// Multiple bindings read a shared preference. No account or SDK login is changed.
class TapTraderModeV1 final {
  using Risk=CounterPositionRiskV1;
public:
  enum class Mode : U { FollowProduct,Net,OpenClose };
  enum class Reason { Allowed,NotReady,InvalidIntent,Unsupported,Busy,Hedged,
                      OppositePosition,Insufficient,AmbiguousDay };
  struct Decision {
    Reason reason{Reason::NotReady};
    Offset native{},intent{};
    Mode mode{};
    bool converted() const { return native!=intent; }
  };
private:
  const U tenant_;
  const Id id_;
  std::atomic<Mode> mode_{Mode::FollowProduct};
public:
  TapTraderModeV1(U tenant,Id id):tenant_(tenant),id_(id) {}
  U tenant() const { return tenant_; }
  const Id& id() const { return id_; }
  bool matches(const Binding& b) const {
    return b.vendor==Vendor::Tap && tenant_ && tenant_==b.scope.tenant_id && id_;
  }
  Mode mode() const { return mode_.load(std::memory_order_relaxed); }
  bool select(U tenant,const Id& trader,Mode choice) {
    if (!tenant || tenant!=tenant_ || !id_ || trader!=id_ || choice>Mode::OpenClose) return false;
    mode_.store(choice,std::memory_order_relaxed);
    return true;
  }

  // The selected mode is sampled once. Only one native order may result.
  // The owner still verifies the instrument, trading authority and risk.
  Decision decide(char product,Offset configured,Offset intent,Side side,U lots,
                  const Risk& risk) const {
    const auto choice=mode();
    if (risk.conversion_pending()) return {Reason::Busy};
    if (choice==Mode::FollowProduct) {
      if (intent!=Offset::Unknown && intent!=configured) return {Reason::InvalidIntent};
      intent=configured;
    } else if (choice==Mode::Net) {
      if (intent!=Offset::Unknown && intent!=Offset::Net) return {Reason::InvalidIntent};
      intent=Offset::Net;
    } else if (intent!=Offset::Open && intent!=Offset::Close && intent!=Offset::CloseToday) {
      return {Reason::InvalidIntent};
    }
    const auto allow=[&](Offset native) {
      return Decision{Reason::Allowed,native,intent,choice};
    };
    if (product!='C' && product!='T' && product!='N') return {Reason::Unsupported};
    const bool net=product=='N';
    const auto& opposite=risk.position(side==Side::Buy ? Direction::Short : Direction::Long);
    const auto& same=risk.position(side==Side::Buy ? Direction::Long : Direction::Short);
    const auto rule=risk.close_rule();
    if (net==(intent==Offset::Net)) {
      if (intent==Offset::CloseToday && product!='T') return {Reason::Unsupported};
      if (intent==Offset::Close && product=='T' &&
          (rule!=Risk::CloseRule::YesterdayFirst || opposite.available_yesterday()<lots))
        return {Reason::AmbiguousDay};
      return allow(intent);
    }
    if (risk.unsettled()) return {Reason::Busy};
    const auto available=opposite.available();
    if (same.available() && available) return {Reason::Hedged};
    if (net) {
      if (intent==Offset::Open) {
        if (available) return {Reason::OppositePosition};
      } else {
        if (available<lots) return {Reason::Insufficient};
        if (intent==Offset::CloseToday && opposite.yesterday) return {Reason::AmbiguousDay};
      }
      return allow(Offset::Net);
    }
    if (!available) return allow(Offset::Open);
    if (available<lots) return {Reason::Insufficient};
    if (product=='T') {
      if (!opposite.yesterday) return allow(Offset::CloseToday);
      if (rule!=Risk::CloseRule::YesterdayFirst || opposite.yesterday<lots)
        return {Reason::AmbiguousDay};
    }
    if (rule==Risk::CloseRule::Explicit) return {Reason::AmbiguousDay};
    return allow(Offset::Close);
  }
};
}

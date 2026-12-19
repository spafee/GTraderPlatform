#pragma once

#include <gtrader/oms/reservation_ledger.hpp>
#include <gtrader/risk/quantity_risk_ledger_v1.hpp>
#include <gtrader/trading_sim/grc2_causal_journal_v1.hpp>

namespace gtrader::execution_projection {
class Grc2CommitGateV1;
class CausalRecoveryV1;

// A process-local value minted only after a witnessed durable GRC2 Ready
// command is applied to the business owner's Risk and OMS state.
class Grc2RoutePermitV1 {
  friend class Grc2CommitGateV1;
  friend class CausalRecoveryV1;
  trading_sim::Grc2JournalAckV1 ack_{};
  risk::AdmissionV1 admission_{};
  oms::ReservationView hold_{};
  bool recovered_{};
  Grc2RoutePermitV1(trading_sim::Grc2JournalAckV1 ack,
      risk::AdmissionV1 admission,oms::ReservationView hold,
      bool recovered=false) noexcept
      :ack_(ack),admission_(admission),hold_(hold),recovered_(recovered) {}
public:
  // Replay reconstructs the reservation and identity for reconciliation only.
  [[nodiscard]] bool recovered() const noexcept { return recovered_; }
  [[nodiscard]] const trading_sim::Grc2JournalAckV1& ack() const noexcept {
    return ack_;
  }
  [[nodiscard]] const risk::AdmissionV1& admission() const noexcept {
    return admission_;
  }
  [[nodiscard]] const oms::ReservationView& hold() const noexcept {
    return hold_;
  }
};

} // namespace gtrader::execution_projection

#pragma once

#include <gtrader/crossing/crossing.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/oms/reservation_ledger.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>

#include <cstdint>

namespace gtrader::execution_flow {

// Logical mapping approved after a Crossing proposal has been admitted into
// OMS. It is not a venue protocol or a trade instruction.
struct AdmittedPairV1 {
  crossing::ProposalV1 proposal{};
  std::uint64_t buy_order_id{};
  std::uint64_t buy_revision{};
  std::uint64_t sell_order_id{};
  std::uint64_t sell_revision{};
  std::uint64_t buy_reservation_id{};
  std::uint64_t sell_reservation_id{};
};

struct AdmittedExternalV1 {
  std::uint64_t tenant_id{};
  std::uint64_t order_id{};
  std::uint64_t revision{};
  std::uint64_t reservation_id{};
};

enum class FlowStatus : std::uint8_t {
  Applied, Replay, NotCommitted, Mismatch, OmsRejected, CheckpointIoError,
  SourceUnavailable
};

[[nodiscard]] FlowStatus apply_confirmed_pair(
    oms::ReservationLedger& orders,
    const execution::ExecutionIngressJournal& ingress,
    const AdmittedPairV1& admitted,
    const runtime::EventIdentityV1& buy_event,
    const runtime::EventIdentityV1& sell_event,
    std::uint64_t command_id);

[[nodiscard]] FlowStatus apply_confirmed_pair(
    oms::DurableReservationLedger& orders,
    const execution::ExecutionIngressJournal& ingress,
    const AdmittedPairV1& admitted,
    const runtime::EventIdentityV1& buy_event,
    const runtime::EventIdentityV1& sell_event,
    std::uint64_t command_id);

[[nodiscard]] FlowStatus apply_confirmed_pair(
    oms::DurableReservationLedger& orders,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const AdmittedPairV1& admitted,
    const runtime::EventIdentityV1& buy_event,
    const runtime::EventIdentityV1& sell_event,
    std::uint64_t command_id);

// Read-only check for a previously checkpointed pair. Never creates a fill.
[[nodiscard]] FlowStatus verify_confirmed_pair(
    const oms::DurableReservationLedger& orders,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const AdmittedPairV1& admitted,
    const runtime::EventIdentityV1& buy_event,
    const runtime::EventIdentityV1& sell_event,
    std::uint64_t command_id);

[[nodiscard]] FlowStatus apply_confirmed_external(
    oms::DurableReservationLedger& orders,
    const execution::ExecutionIngressJournal& ingress,
    const AdmittedExternalV1& admitted,
    const runtime::EventIdentityV1& event,
    std::uint64_t command_id);

} // namespace gtrader::execution_flow

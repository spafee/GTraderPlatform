#pragma once

#include <gtrader/execution_flow/confirmed_pair.hpp>

#include <functional>

namespace gtrader::execution_flow {

// Internal bridge for V3 recovery. Recheck the EMS proof after source facts
// and cuts, immediately before the OMS effect.
[[nodiscard]] FlowStatus apply_confirmed_pair_route_bound(
    oms::DurableReservationLedger& orders,
    const execution::ExecutionIngressJournal& buy_ingress,
    const execution::ExecutionIngressJournal& sell_ingress,
    const AdmittedPairV1& admitted,
    const runtime::EventIdentityV1& buy_event,
    const runtime::EventIdentityV1& sell_event,
    std::uint64_t command_id,
    const std::function<bool()>& route_proof);

} // namespace gtrader::execution_flow

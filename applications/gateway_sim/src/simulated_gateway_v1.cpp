#include <gtrader/gateway_sim/simulated_gateway_v1.hpp>

namespace gtrader::gateway_sim {

std::optional<execution::TradeReportV1> SimulatedGatewayV1::fill(
    const ems::RoutePlanV1& plan,
    const execution::IngressStreamV1& stream,
    std::uint64_t producer_sequence,std::uint64_t event_id,
    std::uint64_t execution_id,std::uint64_t venue_session_id,
    std::uint64_t lots,std::int64_t price_ticks) {
  if (!plan.plan_id || !plan.intent_id || !plan.tenant_id ||
      !plan.account_id || !plan.order_id || !plan.order_revision ||
      !plan.reservation_id || !plan.venue_id || !plan.instrument_id ||
      !plan.risk_token || !plan.lots || plan.limit_price_ticks<=0 ||
      stream.tenant_id!=plan.tenant_id || !stream.producer_id ||
      !stream.partition_key || !stream.epoch || !producer_sequence ||
      !event_id || !execution_id || !venue_session_id ||
      (plan.expected_venue_session_id &&
       venue_session_id!=plan.expected_venue_session_id) || !lots ||
      lots>plan.lots || price_ticks<=0 ||
      (plan.side==contracts::Side::Buy &&
       price_ticks>plan.limit_price_ticks) ||
      (plan.side==contracts::Side::Sell &&
       price_ticks<plan.limit_price_ticks) ||
      (plan.side!=contracts::Side::Buy &&
       plan.side!=contracts::Side::Sell)) return std::nullopt;
  return execution::TradeReportV1{
      {event_id,plan.tenant_id,stream.partition_key,stream.producer_id,
       producer_sequence,plan.intent_id,plan.plan_id,1},
      execution_id,plan.order_id,plan.order_revision,plan.account_id,
      venue_session_id,plan.venue_id,plan.instrument_id,plan.side,
      lots,price_ticks};
}

} // namespace gtrader::gateway_sim

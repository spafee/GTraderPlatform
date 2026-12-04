#include <gtrader/crossing/crossing.hpp>
#include <gtrader/ems/durable_route_outbox_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/gateway_sim/simulated_gateway_v1.hpp>
#include <gtrader/positions/position_delta_projection.hpp>
#include <gtrader/risk/external_fill_reconciler_v1.hpp>

#include <cassert>
#include <filesystem>
#include <string>
#include <unistd.h>

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-crossing-residual-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto internal_path=dir/"internal.gtw";
  const auto external_path=dir/"external.gtw";
  const auto oms_path=dir/"orders.omj";
  const auto risk_path=dir/"risk.grk";
  const auto route_path=dir/"external.gro";
  const execution::IngressStreamV1 internal_stream{1,90,7,42};
  const execution::IngressStreamV1 external_stream{1,91,7,43};
  const contracts::ExecutionIntentV1 buy{101,1,10,501,7,99,
      contracts::Side::Buy,110,80,3101};
  const contracts::ExecutionIntentV1 sell{102,1,20,502,7,99,
      contracts::Side::Sell,90,60,3102};
  const crossing::PolicySnapshotV1 policy{5,{{1,10,20,7,99}}};
  const crossing::ReferencePriceV1 price{7,99,100,11,5};
  const runtime::EventEnvelopeV1 audit{90,1,99,45,1,5,6,1};
  const auto proposal=crossing::propose(buy,sell,policy,price,audit);
  assert(proposal.proposal && proposal.proposal->quantity_lots==60);
  {
    execution::ExecutionIngressJournal internal(internal_path,internal_stream);
    execution::ExecutionIngressJournal external(external_path,external_stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(internal.healthy() && external.healthy() && registry.healthy());
    assert(registry.register_source(internal));
    assert(registry.register_source(external));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{internal_stream,external_stream}));
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(registry.healthy() && manifest);
  {
    oms::DurableReservationLedger oms(oms_path);
    ems::DurableRouteOutboxV1 outbox(route_path);
    const auto admission_check=[&](const execution::TradeReportV1& report) {
      return outbox.verifies_report(70,report,external_stream);
    };
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::CreateIfMissing,{}, {},admission_check);
    auto sources=execution_flow::open_registered_sources(registry);
    assert(oms.healthy() && risk.healthy() && sources && sources->size()==2);
    assert(oms.add({1,1001,1,10,7,99,80,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.add({1,1002,1,20,7,99,60,contracts::Side::Sell})==
           oms::Status::Ok);
    assert(oms.reserve_pair(1,1,1001,1,1002,1,5001,5002,60)==
           oms::Status::Ok);
    assert(oms.reserve_external(6,1,1001,1,6001,21)==
           oms::Status::NoCapacity);
    assert(oms.reserve_external(6,1,1001,1,6001,20)==
           oms::Status::IdempotencyConflict);
    assert(oms.reserve_external(7,1,1001,1,6002,20)==
           oms::Status::Ok);
    const auto before=oms.snapshot(1,1001);
    assert(before && before->internal==60 && before->external==20 &&
           before->executed==0 && before->available()==0);

    assert(risk.set_limit({1,10,99},20));
    auto residual=buy;
    residual.open_quantity_lots=20;
    residual.risk_admission_token=0;
    const auto admission=risk.admit(1,residual).admission;
    assert(admission);
    residual.risk_admission_token=admission->token;
    assert(outbox.healthy());
    assert(outbox.enqueue(70,residual,*admission,risk,oms,*manifest,
        registry,*sources,1001,1,6002)==ems::OutboxEnqueueStatusV1::Ready);
    assert(outbox.bind_expected_session(70,4001,external_stream,*manifest,
        registry)==ems::OutboxEnqueueStatusV1::Ready);
    const auto claim=outbox.claim(70,risk,oms,*manifest,registry,*sources);
    assert(claim.status==ems::OutboxClaimStatusV1::Claimed && claim.plan);
    sources.reset();

    execution::ExecutionIngressJournal external(external_path,external_stream,
        {},execution::IngressOpenMode::RecoverExisting,{},admission_check);
    assert(external.healthy() && external.enable_strict_trade_admission());
    for (std::uint64_t part=0;part<2;++part) {
      const auto report=gateway_sim::SimulatedGatewayV1::fill(
          *claim.plan,external_stream,part+1,part+1,500+part,4001,10,100);
      assert(report && admission_check(*report));
      assert(external.commit_raw_trade(*report).status==
             execution::IngressAppendStatus::RawDurable);
      assert(external.classify_raw_trade().ack==
             execution::AckLevel::BusinessApplied);
      assert(risk::ExternalFillReconcilerV1::apply(risk,oms,external,
          admission->token,6002,30+part,*report)==
          risk::FillReconcileStatusV1::Applied);
      assert(risk::ExternalFillReconcilerV1::apply(risk,oms,external,
          admission->token,6002,30+part,*report)==
          risk::FillReconcileStatusV1::Replay);
      const auto order=oms.snapshot(1,1001);
      assert(order && order->internal==60 && order->external==10*(1-part) &&
             order->executed==10*(part+1) && order->available()==0);
      assert(risk.oms_consistent(oms));
      if (part==0) {
        assert(oms.request_cancel_external(40,1,6002)==oms::Status::Ok);
        const auto pending=oms.snapshot_hold(1,6002);
        assert(pending && pending->cancel_pending && pending->lots==10);
      }
    }
    const auto positions=positions::PositionDeltaProjectionV1::rebuild(external);
    assert(positions && positions->source_fact_count()==2 &&
           positions->delta_lots(1,10,99)==20);
  }
  {
    ems::DurableRouteOutboxV1 outbox(
        route_path,ems::OutboxOpenModeV1::RecoverExisting);
    assert(outbox.healthy() && outbox.state(70)==
           ems::RouteHandoffStateV1::HandoffUnknown);
    const auto admission_check=[&](const execution::TradeReportV1& report) {
      return outbox.verifies_report(70,report,external_stream);
    };
    oms::DurableReservationLedger oms(oms_path);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{}, {},admission_check);
    execution::ExecutionIngressJournal external(external_path,external_stream,
        {},execution::IngressOpenMode::RecoverExisting,{},admission_check);
    assert(external.healthy() && oms.healthy() && risk.healthy());
    assert(external.ledger().size()==2 && risk.oms_consistent(oms));
    assert(oms.reserve_external(6,1,1001,1,6001,21)==
           oms::Status::NoCapacity);
    assert(oms.reserve_external(7,1,1001,1,6002,20)==
           oms::Status::Replay);
    assert(oms.request_cancel_external(40,1,6002)==oms::Status::Replay);
    const auto order=oms.snapshot(1,1001);
    assert(order && order->internal==60 && order->external==0 &&
           order->executed==20 && order->available()==0);
    const auto positions=positions::PositionDeltaProjectionV1::rebuild(external);
    assert(positions && positions->source_fact_count()==2 &&
           positions->delta_lots(1,10,99)==20);
  }
  std::filesystem::remove_all(dir);
}

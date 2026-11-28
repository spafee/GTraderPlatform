#include <gtrader/ems/route_planner_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/gateway_sim/simulated_gateway_v1.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/positions/position_delta_projection.hpp>
#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/risk/external_fill_reconciler_v1.hpp>
#include <gtrader/risk/quantity_risk_ledger_v1.hpp>
#include <gtrader/strategy_sim/quote_intent_v1.hpp>

#include <cassert>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <unistd.h>

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-risk-route-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto oms_path=dir/"orders.omj";
  const auto ingress_path=dir/"fills.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto risk_path=dir/"risk.grk";
  const execution::IngressStreamV1 stream{1,90,7,42};
  {
    execution::ExecutionIngressJournal source(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(source.healthy() && registry.register_source(source));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(registry.healthy() && manifest);
  {
  risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry);
  assert(risk.healthy());
  auto sources=execution_flow::open_registered_sources(registry);
  assert(sources && sources->size()==1);
  const strategy_sim::QuoteSourceV1 quote_source{1,20,3,7};
  const contracts::MarketReferenceV1 market_reference{
      {1,1,"USD",2},{2,1,"America/New_York"},
      {1,10,300,1},{7,99,1,1,2,{1,2},{1,0},{100,0}}};
  strategy_sim::QuoteIntentEvaluatorV1 strategy({
      quote_source,10,300,7,99,contracts::Side::Buy,100,4,99,10,10},
      market_reference);
  const strategy_sim::NormalizedTopOfBookV1 quote{
      quote_source,1,7,99,100,101,{2,1,20241128},98,99,2,4};
  const auto candidate=strategy.evaluate(quote,105);
  assert(candidate.status==strategy_sim::QuoteDecisionStatusV1::Candidate &&
         candidate.intent && candidate.intent->risk_admission_token==0);
  const auto intent=*candidate.intent;
  assert(intent.intent_id==100 && intent.limit_price_ticks==100);
  assert(risk.set_limit({1,10,99},5));
  const auto admitted=risk.admit(1,intent);
  assert(admitted.status==risk::AdmissionStatusV1::Accepted);
  assert(admitted.admission && admitted.admission->token);
  const auto replayed_quote=strategy.evaluate(quote,105);
  assert(replayed_quote.status==
         strategy_sim::QuoteDecisionStatusV1::ReplayCandidate &&
         replayed_quote.intent);
  const auto retry=risk.admit(1,*replayed_quote.intent);
  assert(retry.status==risk::AdmissionStatusV1::Replay);
  assert(retry.admission && retry.admission->token==admitted.admission->token);
  assert(risk.admit(4,intent).status==
         risk::AdmissionStatusV1::IdempotencyConflict);
  auto excessive=intent;
  excessive.intent_id=101;
  excessive.open_quantity_lots=2;
  assert(risk.admit(2,excessive).status==
         risk::AdmissionStatusV1::LimitExceeded);
  assert(risk.reserved_lots({1,10,99})==4);
  {
    oms::DurableReservationLedger oms(oms_path);
    assert(oms.healthy());
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(11,1,901,1,801,4)==oms::Status::Ok);
    auto routed=intent;
    routed.risk_admission_token=admitted.admission->token;
    assert(!ems::RoutePlannerV1::plan(
        70,routed,*admitted.admission,risk,oms,*manifest,registry,{},901,1,801));
    sources.reset();
    const auto old_source=dir/"old-fills.gtw";
    std::filesystem::rename(ingress_path,old_source);
    std::filesystem::copy_file(old_source,ingress_path);
    execution_flow::OpenedIngressSourcesV1 replaced;
    replaced.push_back(std::make_unique<execution::ExecutionIngressJournal>(
        ingress_path,stream,std::function<int(int)>{},
        execution::IngressOpenMode::RecoverExisting));
    assert(replaced[0]->healthy());
    assert(!ems::RoutePlannerV1::plan(
        70,routed,*admitted.admission,risk,oms,*manifest,registry,
        replaced,901,1,801));
    replaced.clear();
    std::filesystem::remove(ingress_path);
    std::filesystem::rename(old_source,ingress_path);
    sources=execution_flow::open_registered_sources(registry);
    assert(sources && sources->size()==1);
    auto& ingress=*(*sources)[0];
    const auto plan=ems::RoutePlannerV1::plan(
        70,routed,*admitted.admission,risk,oms,*manifest,registry,*sources,901,1,801);
    assert(plan && plan->tenant_id==1 && plan->venue_id==7);
    assert(plan->lots==4 && plan->reservation_id==801);
    const auto risk_before_verify=risk.journal_position();
    assert(risk_before_verify);
    assert(ems::RoutePlannerV1::verifies_bound(
        *plan,routed,*admitted.admission,risk,oms,*manifest,registry,*sources));
    assert(risk.journal_position()==risk_before_verify);
    auto changed_plan=*plan;
    ++changed_plan.lots;
    assert(!ems::RoutePlannerV1::verifies_bound(
        changed_plan,routed,*admitted.admission,risk,oms,*manifest,registry,
        *sources));
    assert(risk.journal_position()==risk_before_verify);
    assert(ems::RoutePlannerV1::plan(
        70,routed,*admitted.admission,risk,oms,*manifest,registry,*sources,901,1,801)==plan);
    auto wrong=routed;
    wrong.account_id=11;
    assert(!ems::RoutePlannerV1::plan(
        70,wrong,*admitted.admission,risk,oms,*manifest,registry,*sources,901,1,801));
    wrong=routed;
    wrong.risk_admission_token=admitted.admission->token+1;
    assert(!ems::RoutePlannerV1::plan(
        70,wrong,*admitted.admission,risk,oms,*manifest,registry,*sources,901,1,801));
    assert(!ems::RoutePlannerV1::plan(
        70,routed,*admitted.admission,risk,oms,*manifest,registry,*sources,901,1,802));
    assert(oms.add({1,902,1,10,7,99,4,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(13,1,902,1,802,4)==oms::Status::Ok);
    assert(!ems::RoutePlannerV1::plan(
        71,routed,*admitted.admission,risk,oms,*manifest,registry,*sources,902,1,802));
    assert(oms.release_external(14,1,802)==oms::Status::Ok);
    const auto rejected_intent=excessive;
    excessive.intent_id=102;
    excessive.open_quantity_lots=1;
    const auto second=risk.admit(3,excessive);
    assert(second.admission);
    assert(oms.add({1,903,1,10,7,99,1,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(15,1,903,1,803,1)==oms::Status::Ok);
    auto routed_second=excessive;
    routed_second.risk_admission_token=second.admission->token;
    assert(ingress.healthy());
    const auto fill=gateway_sim::SimulatedGatewayV1::fill(
        *plan,stream,10,700,500,4001,4,100);
    assert(fill && fill->envelope.causation_id==70);
    assert(!gateway_sim::SimulatedGatewayV1::fill(
        *plan,stream,10,700,500,4001,4,101));
    assert(risk.consume_fill(admitted.admission->token,*fill,ingress)==
           risk::ConsumeStatusV1::UnconfirmedFact);
    assert(ingress.append(*fill).ack==execution::AckLevel::BusinessApplied);
    assert(ingress.append(*fill).status==
           execution::IngressAppendStatus::Replay);
    assert(!ems::RoutePlannerV1::plan(
        72,routed_second,*second.admission,risk,oms,*manifest,registry,
        *sources,903,1,803));
    auto wrong_sequence=*fill;
    wrong_sequence.envelope.producer_sequence=11;
    assert(risk.consume_fill(admitted.admission->token,
                             wrong_sequence,ingress)==
           risk::ConsumeStatusV1::UnconfirmedFact);
    assert(oms.apply_external_fill_v2(12,1,7,4001,801,500,4)==
           oms::Status::Ok);
    assert(oms.apply_external_fill_v2(12,1,7,4001,801,500,4)==
           oms::Status::Replay);
    assert(!risk.oms_consistent(oms));
    assert(!ems::RoutePlannerV1::plan(
        72,routed_second,*second.admission,risk,oms,*manifest,registry,
        *sources,903,1,803));
    assert(risk.consume_fill(admitted.admission->token,*fill,ingress)==
           risk::ConsumeStatusV1::Applied);
    assert(risk.oms_consistent(oms));
    assert(risk.consume_fill(admitted.admission->token,*fill,ingress)==
           risk::ConsumeStatusV1::Replay);
    auto wrong_fill=*fill;
    wrong_fill.venue_id=8;
    assert(risk.consume_fill(admitted.admission->token,wrong_fill,ingress)==
           risk::ConsumeStatusV1::ScopeMismatch);
    assert(risk.reserved_lots({1,10,99})==1);
    assert(risk.admit(2,rejected_intent).status==
           risk::AdmissionStatusV1::LimitExceeded);
    assert(risk.admit(5,rejected_intent).status==
           risk::AdmissionStatusV1::IdempotencyConflict);
    const auto second_plan=ems::RoutePlannerV1::plan(
        72,routed_second,*second.admission,risk,oms,*manifest,registry,*sources,903,1,803);
    assert(second_plan);
    const auto second_fill=gateway_sim::SimulatedGatewayV1::fill(
        *second_plan,stream,11,701,500,4002,1,100);
    assert(second_fill);
    assert(ingress.append(*second_fill).ack==
           execution::AckLevel::BusinessApplied);
    assert(risk.consume_fill(second.admission->token,*second_fill,ingress)==
           risk::ConsumeStatusV1::Applied);
    assert(!risk.oms_consistent(oms));
    assert(oms.apply_external_fill_v2(16,1,7,4002,803,500,1)==
           oms::Status::Ok);
    assert(risk.oms_consistent(oms));
    const auto view=oms.snapshot(1,901);
    assert(view && view->external==0 && view->executed==4);
    const auto positions=positions::PositionDeltaProjectionV1::rebuild(ingress);
    assert(positions && positions->delta_lots(1,10,99)==5);
  }
  sources.reset();
  }
  {
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(risk.healthy() && oms.healthy() && ingress.healthy());
    assert(risk.reserved_lots({1,10,99})==0);
    assert(risk.oms_consistent(oms));
    const auto view=oms.snapshot(1,901);
    assert(view && view->executed==4 && view->external==0);
    const auto positions=positions::PositionDeltaProjectionV1::rebuild(ingress);
    assert(positions && positions->delta_lots(1,10,99)==5);
  }
  {
    const auto gap_oms_path=dir/"gap-orders.omj";
    const auto gap_risk_path=dir/"gap-risk.grk";
    const auto gap_ingress_path=dir/"gap-fills.gtw";
    const auto gap_registry_path=dir/"gap-sources.gts";
    const auto gap_manifest_path=dir/"gap-sources.gtm";
    const execution::IngressStreamV1 gap_stream{1,91,8,43};
    {
      execution::ExecutionIngressJournal source(gap_ingress_path,gap_stream);
      execution_flow::DurableIngressSourceRegistry sources(gap_registry_path);
      assert(source.healthy() && sources.register_source(source));
      assert(execution_flow::DurableSourceManifestV1::publish(
          gap_manifest_path,1,sources,{gap_stream}));
    }
    execution_flow::DurableIngressSourceRegistry gap_registry(
        gap_registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto gap_manifest=execution_flow::DurableSourceManifestV1::recover(
        gap_manifest_path);
    assert(gap_registry.healthy() && gap_manifest);
    const contracts::ExecutionIntentV1 gap_intent{
        200,1,10,300,7,99,contracts::Side::Buy,100,2,0};
    std::optional<risk::AdmissionV1> gap_admission;
    std::optional<execution::TradeReportV1> gap_fill;
    std::optional<execution::TradeReportV1> reverse_gap_fill;
    {
      risk::DurableQuantityRiskLedgerV1 gap_risk(
          gap_risk_path,*gap_manifest,gap_registry);
      oms::DurableReservationLedger gap_oms(gap_oms_path);
      auto gap_sources=execution_flow::open_registered_sources(gap_registry);
      assert(gap_risk.healthy() && gap_oms.healthy() && gap_sources);
      assert(gap_risk.set_limit({1,10,99},3));
      gap_admission=gap_risk.admit(20,gap_intent).admission;
      assert(gap_admission);
      assert(gap_oms.add({1,904,1,10,7,99,2,contracts::Side::Buy})==
             oms::Status::Ok);
      assert(gap_oms.reserve_external(21,1,904,1,804,2)==oms::Status::Ok);
      auto routed=gap_intent;
      routed.risk_admission_token=gap_admission->token;
      const auto gap_plan=ems::RoutePlannerV1::plan(
          73,routed,*gap_admission,gap_risk,gap_oms,*gap_manifest,
          gap_registry,*gap_sources,904,1,804);
      assert(gap_plan);
      gap_fill=gateway_sim::SimulatedGatewayV1::fill(
          *gap_plan,gap_stream,1,702,500,4003,2,100);
      assert(gap_fill);
      assert(risk::ExternalFillReconcilerV1::apply(
          gap_risk,gap_oms,*(*gap_sources)[0],gap_admission->token,
          804,22,*gap_fill)==risk::FillReconcileStatusV1::RiskRejected);
      const auto unchanged=gap_oms.snapshot_hold(1,804);
      assert(unchanged && unchanged->lots==2);
      assert((*gap_sources)[0]->append(*gap_fill).ack==
             execution::AckLevel::BusinessApplied);
      assert(!gap_risk.discover_unreconciled(gap_oms,*gap_sources));
      assert(!gap_risk.register_fill(gap_admission->token,21,
          *gap_fill,gap_oms,*(*gap_sources)[0]));
      assert(gap_risk.register_fill(gap_admission->token,22,
          *gap_fill,gap_oms,*(*gap_sources)[0]));
      assert(gap_risk.register_fill(gap_admission->token,22,
          *gap_fill,gap_oms,*(*gap_sources)[0]));
      assert(!gap_risk.register_fill(gap_admission->token,26,
          *gap_fill,gap_oms,*(*gap_sources)[0]));
      const auto both_missing=gap_risk.discover_unreconciled(
          gap_oms,*gap_sources);
      assert(both_missing && both_missing->size()==1 &&
             both_missing->front().side==risk::PendingFillSideV1::MissingBoth &&
             both_missing->front().oms_command_id==22);
    }
    {
      risk::DurableQuantityRiskLedgerV1 gap_risk(
          gap_risk_path,*gap_manifest,gap_registry,
          risk::RiskJournalOpenModeV1::RecoverExisting);
      oms::DurableReservationLedger gap_oms(gap_oms_path);
      auto gap_sources=execution_flow::open_registered_sources(gap_registry);
      assert(gap_risk.healthy() && gap_oms.healthy() && gap_sources);
      const auto recovered_both=gap_risk.discover_unreconciled(
          gap_oms,*gap_sources);
      assert(recovered_both && recovered_both->size()==1 &&
             recovered_both->front().side==risk::PendingFillSideV1::MissingBoth &&
             recovered_both->front().oms_command_id==22);
      assert(gap_oms.apply_external_fill_v2(22,1,7,4003,804,500,2)==
             oms::Status::Ok);
      assert(!gap_risk.oms_consistent(gap_oms));
      const auto pending=gap_risk.discover_unreconciled(gap_oms,*gap_sources);
      assert(pending && pending->size()==1 &&
             pending->front().side==risk::PendingFillSideV1::OmsOnly &&
             pending->front().token==gap_admission->token);
    }
    {
      risk::DurableQuantityRiskLedgerV1 gap_risk(
          gap_risk_path,*gap_manifest,gap_registry,
          risk::RiskJournalOpenModeV1::RecoverExisting);
      oms::DurableReservationLedger gap_oms(gap_oms_path);
      auto gap_sources=execution_flow::open_registered_sources(gap_registry);
      assert(gap_risk.healthy());
      assert(gap_oms.healthy());
      assert(gap_sources);
      auto& gap_ingress=*(*gap_sources)[0];
      assert(gap_ingress.healthy());
      assert(gap_risk.reserved_lots({1,10,99})==2);
      assert(!gap_risk.oms_consistent(gap_oms));
      const auto recovered_pending=gap_risk.discover_unreconciled(
          gap_oms,*gap_sources);
      assert(recovered_pending && recovered_pending->size()==1 &&
             recovered_pending->front().side==risk::PendingFillSideV1::OmsOnly &&
             recovered_pending->front().oms_command_id==22);
      const auto another=gap_risk.admit(23,{201,1,10,300,7,99,
          contracts::Side::Buy,100,1,0});
      assert(another.admission);
      assert(gap_oms.add({1,905,1,10,7,99,1,contracts::Side::Buy})==
             oms::Status::Ok);
      assert(gap_oms.reserve_external(24,1,905,1,805,1)==oms::Status::Ok);
      auto routed=another.admission->intent;
      routed.risk_admission_token=another.admission->token;
      assert(!ems::RoutePlannerV1::plan(74,routed,*another.admission,
          gap_risk,gap_oms,*gap_manifest,gap_registry,*gap_sources,905,1,805));
      assert(risk::ExternalFillReconcilerV1::apply(
          gap_risk,gap_oms,gap_ingress,gap_admission->token,804,22,*gap_fill)==
          risk::FillReconcileStatusV1::Applied);
      assert(risk::ExternalFillReconcilerV1::apply(
          gap_risk,gap_oms,gap_ingress,gap_admission->token,804,22,*gap_fill)==
          risk::FillReconcileStatusV1::Replay);
      assert(gap_risk.oms_consistent(gap_oms));
      const auto after_repair=gap_risk.discover_unreconciled(
          gap_oms,*gap_sources);
      assert(after_repair && after_repair->empty());
      const auto resumed_plan=ems::RoutePlannerV1::plan(74,routed,*another.admission,
          gap_risk,gap_oms,*gap_manifest,gap_registry,*gap_sources,905,1,805);
      assert(resumed_plan);
      reverse_gap_fill=gateway_sim::SimulatedGatewayV1::fill(
          *resumed_plan,gap_stream,2,703,500,4004,1,100);
      assert(reverse_gap_fill);
      assert(gap_ingress.append(*reverse_gap_fill).ack==
             execution::AckLevel::BusinessApplied);
      assert(!gap_risk.register_fill(another.admission->token,22,
          *reverse_gap_fill,gap_oms,gap_ingress));
      assert(gap_risk.register_fill(another.admission->token,25,
          *reverse_gap_fill,gap_oms,gap_ingress));
      assert(gap_risk.consume_fill(another.admission->token,
          *reverse_gap_fill,gap_ingress)==risk::ConsumeStatusV1::Applied);
      assert(!gap_risk.oms_consistent(gap_oms));
      const auto risk_ahead=gap_risk.discover_unreconciled(
          gap_oms,*gap_sources);
      assert(risk_ahead && risk_ahead->size()==1 &&
             risk_ahead->front().side==risk::PendingFillSideV1::RiskOnly &&
             risk_ahead->front().oms_command_id==25);
    }
    {
      risk::DurableQuantityRiskLedgerV1 gap_risk(
          gap_risk_path,*gap_manifest,gap_registry,
          risk::RiskJournalOpenModeV1::RecoverExisting);
      oms::DurableReservationLedger gap_oms(gap_oms_path);
      assert(gap_risk.healthy() && gap_oms.healthy());
      assert(!gap_risk.oms_consistent(gap_oms));
      auto gap_sources=execution_flow::open_registered_sources(gap_registry);
      assert(gap_sources && gap_sources->size()==1);
      auto& gap_ingress=*(*gap_sources)[0];
      const auto recovered_risk_ahead=gap_risk.discover_unreconciled(
          gap_oms,*gap_sources);
      assert(recovered_risk_ahead && recovered_risk_ahead->size()==1 &&
             recovered_risk_ahead->front().side==risk::PendingFillSideV1::RiskOnly &&
             recovered_risk_ahead->front().oms_command_id==25);
      assert(risk::ExternalFillReconcilerV1::apply(
          gap_risk,gap_oms,gap_ingress,2,804,25,*reverse_gap_fill)==
          risk::FillReconcileStatusV1::Invalid);
      assert(risk::ExternalFillReconcilerV1::apply_discovered(
          gap_risk,gap_oms,*gap_sources,recovered_risk_ahead->front())==
          risk::FillReconcileStatusV1::Applied);
      assert(gap_risk.oms_consistent(gap_oms));
      const auto complete=gap_risk.discover_unreconciled(gap_oms,*gap_sources);
      assert(complete && complete->empty());
    }
  }
  {
    const auto batch_oms_path=dir/"batch-orders.omj";
    const auto batch_risk_path=dir/"batch-risk.grk";
    const auto batch_ingress_path=dir/"batch-fills.gtw";
    const auto batch_second_ingress_path=dir/"batch-second-fills.gtw";
    const auto batch_registry_path=dir/"batch-sources.gts";
    const auto batch_manifest_path=dir/"batch-sources.gtm";
    const execution::IngressStreamV1 batch_stream{1,92,9,44};
    const execution::IngressStreamV1 batch_second_stream{1,93,10,45};
    {
      execution::ExecutionIngressJournal source(batch_ingress_path,batch_stream);
      execution::ExecutionIngressJournal second_source(
          batch_second_ingress_path,batch_second_stream);
      execution_flow::DurableIngressSourceRegistry sources(batch_registry_path);
      assert(source.healthy() && second_source.healthy());
      assert(sources.register_source(source) &&
             sources.register_source(second_source));
      assert(execution_flow::DurableSourceManifestV1::publish(
          batch_manifest_path,1,sources,{batch_stream,batch_second_stream}));
    }
    execution_flow::DurableIngressSourceRegistry batch_registry(
        batch_registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto batch_manifest=execution_flow::DurableSourceManifestV1::recover(
        batch_manifest_path);
    assert(batch_registry.healthy() && batch_manifest);
    {
      risk::DurableQuantityRiskLedgerV1 batch_risk(
          batch_risk_path,*batch_manifest,batch_registry);
      oms::DurableReservationLedger batch_oms(batch_oms_path);
      auto batch_sources=execution_flow::open_registered_sources(batch_registry);
      assert(batch_risk.healthy() && batch_oms.healthy() && batch_sources);
      assert(batch_risk.set_limit({1,10,99},3));
      const contracts::ExecutionIntentV1 first_intent{
          301,1,10,300,7,99,contracts::Side::Buy,100,2,0};
      const contracts::ExecutionIntentV1 second_intent{
          302,1,10,300,7,99,contracts::Side::Buy,100,1,0};
      const auto first=batch_risk.admit(31,first_intent).admission;
      const auto second=batch_risk.admit(32,second_intent).admission;
      assert(first && second);
      assert(batch_oms.add({1,1001,1,10,7,99,2,contracts::Side::Buy})==
             oms::Status::Ok);
      assert(batch_oms.add({1,1002,1,10,7,99,1,contracts::Side::Buy})==
             oms::Status::Ok);
      assert(batch_oms.reserve_external(33,1,1001,1,1101,2)==oms::Status::Ok);
      assert(batch_oms.reserve_external(34,1,1002,1,1102,1)==oms::Status::Ok);
      auto first_routed=first_intent;
      auto second_routed=second_intent;
      first_routed.risk_admission_token=first->token;
      second_routed.risk_admission_token=second->token;
      const auto first_plan=ems::RoutePlannerV1::plan(81,first_routed,*first,
          batch_risk,batch_oms,*batch_manifest,batch_registry,*batch_sources,
          1001,1,1101);
      const auto second_plan=ems::RoutePlannerV1::plan(82,second_routed,*second,
          batch_risk,batch_oms,*batch_manifest,batch_registry,*batch_sources,
          1002,1,1102);
      assert(first_plan && second_plan);
      const auto first_fill=gateway_sim::SimulatedGatewayV1::fill(
          *first_plan,batch_stream,1,801,500,5001,2,100);
      const auto second_fill=gateway_sim::SimulatedGatewayV1::fill(
          *second_plan,batch_second_stream,1,802,500,5002,1,100);
      assert(first_fill && second_fill);
      assert(batch_sources->size()==2);
      auto& ingress=*(*batch_sources)[0];
      auto& second_ingress=*(*batch_sources)[1];
      assert(ingress.append(*first_fill).ack==execution::AckLevel::BusinessApplied);
      assert(second_ingress.append(*second_fill).ack==
             execution::AckLevel::BusinessApplied);
      assert(batch_oms.apply_external_fill_v2(35,1,7,5001,1101,500,2)==
             oms::Status::Ok);
      assert(batch_risk.consume_fill(second->token,*second_fill,second_ingress)==
             risk::ConsumeStatusV1::Applied);
      assert(!batch_risk.oms_consistent(batch_oms));
    }
    {
      risk::DurableQuantityRiskLedgerV1 batch_risk(
          batch_risk_path,*batch_manifest,batch_registry,
          risk::RiskJournalOpenModeV1::RecoverExisting);
      oms::DurableReservationLedger batch_oms(batch_oms_path);
      auto batch_sources=execution_flow::open_registered_sources(batch_registry);
      assert(batch_risk.healthy() && batch_oms.healthy() && batch_sources);
      auto omitted=std::move(batch_sources->back());
      batch_sources->pop_back();
      assert(!batch_risk.discover_unreconciled(batch_oms,*batch_sources));
      batch_sources->push_back(std::move(omitted));
      const auto pending=batch_risk.discover_unreconciled(batch_oms,*batch_sources);
      assert(pending && pending->size()==2 &&
             pending->at(0).side==risk::PendingFillSideV1::OmsOnly &&
             pending->at(1).side==risk::PendingFillSideV1::RiskOnly &&
             pending->at(0).source_index==0 &&
             pending->at(1).source_index==1 &&
             pending->at(1).oms_command_id==0);
      const auto blocked=risk::ExternalFillReconcilerV1::apply_all_discovered(
          batch_risk,batch_oms,*batch_sources);
      assert(blocked.status==risk::FillBatchStatusV1::MissingBinding &&
             blocked.completed==0);
      const auto& first_pending=pending->at(0);
      auto& ingress=*(*batch_sources)[first_pending.source_index];
      assert(!batch_risk.register_fill(first_pending.token,33,
          first_pending.report,batch_oms,ingress));
      assert(!batch_risk.register_fill(first_pending.token,35,
          first_pending.report,batch_oms,ingress));
      assert(batch_risk.register_fill(first_pending.token,37,
          first_pending.report,batch_oms,ingress));
      const auto& second_pending=pending->at(1);
      assert(batch_risk.register_fill(second_pending.token,36,
          second_pending.report,batch_oms,
          *(*batch_sources)[second_pending.source_index]));
      const auto result=risk::ExternalFillReconcilerV1::apply_all_discovered(
          batch_risk,batch_oms,*batch_sources);
      assert(result.status==risk::FillBatchStatusV1::Converged &&
             result.completed==2 && batch_risk.oms_consistent(batch_oms));
      const auto replay=risk::ExternalFillReconcilerV1::apply_all_discovered(
          batch_risk,batch_oms,*batch_sources);
      assert(replay.status==risk::FillBatchStatusV1::Converged &&
             replay.completed==0);
      assert(batch_risk.reserved_lots({1,10,99})==0);
      const auto first_view=batch_oms.snapshot(1,1001);
      const auto second_view=batch_oms.snapshot(1,1002);
      assert(first_view && first_view->executed==2 &&
             second_view && second_view->executed==1);
      auto unbound_fill=second_pending.report;
      const contracts::ExecutionIntentV1 next_intent{
          303,1,10,300,7,99,contracts::Side::Buy,100,1,0};
      const auto next=batch_risk.admit(38,next_intent).admission;
      assert(next);
      assert(batch_oms.add({1,1003,1,10,7,99,1,contracts::Side::Buy})==
             oms::Status::Ok);
      assert(batch_oms.reserve_external(39,1,1003,1,1103,1)==oms::Status::Ok);
      auto next_routed=next_intent;
      next_routed.risk_admission_token=next->token;
      assert(ems::RoutePlannerV1::plan(83,next_routed,*next,batch_risk,batch_oms,
          *batch_manifest,batch_registry,*batch_sources,1003,1,1103));
      unbound_fill.envelope.event_id=803;
      unbound_fill.envelope.producer_sequence=2;
      unbound_fill.execution_id=5003;
      unbound_fill.order_id=9999;
      assert((*batch_sources)[1]->append(unbound_fill).ack==
             execution::AckLevel::BusinessApplied);
      assert(!batch_risk.discover_unreconciled(batch_oms,*batch_sources));
      assert(!ems::RoutePlannerV1::plan(83,next_routed,*next,batch_risk,
          batch_oms,*batch_manifest,batch_registry,*batch_sources,
          1003,1,1103));
    }
    {
      risk::DurableQuantityRiskLedgerV1 recovered_risk(
          batch_risk_path,*batch_manifest,batch_registry,
          risk::RiskJournalOpenModeV1::RecoverExisting);
      oms::DurableReservationLedger recovered_oms(batch_oms_path);
      auto recovered_sources=execution_flow::open_registered_sources(
          batch_registry);
      assert(recovered_risk.healthy() && recovered_oms.healthy() &&
             recovered_sources && recovered_sources->size()==2);
      assert(!recovered_risk.discover_unreconciled(
          recovered_oms,*recovered_sources));
    }
  }
  {
    const auto cancel_source_path=dir/"cancel-gate.gtw";
    const auto cancel_registry_path=dir/"cancel-gate.gts";
    const auto cancel_manifest_path=dir/"cancel-gate.gtm";
    const execution::IngressStreamV1 cancel_stream{1,95,12,47};
    {
      execution::ExecutionIngressJournal source(cancel_source_path,cancel_stream);
      execution_flow::DurableIngressSourceRegistry registered(
          cancel_registry_path);
      assert(source.healthy() && registered.register_source(source));
      assert(execution_flow::DurableSourceManifestV1::publish(
          cancel_manifest_path,1,registered,{cancel_stream}));
    }
    execution_flow::DurableIngressSourceRegistry registered(
        cancel_registry_path,
        execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto required=execution_flow::DurableSourceManifestV1::recover(
        cancel_manifest_path);
    assert(required && registered.healthy());
    risk::DurableQuantityRiskLedgerV1 cancel_risk(
        dir/"cancel-gate.grk",*required,registered);
    oms::DurableReservationLedger cancel_oms(dir/"cancel-gate.omj");
    auto cancel_sources=execution_flow::open_registered_sources(registered);
    assert(cancel_risk.healthy() && cancel_oms.healthy() && cancel_sources);
    const contracts::ExecutionIntentV1 cancel_intent{
        304,1,10,300,7,99,contracts::Side::Buy,100,1,0};
    assert(cancel_risk.set_limit({1,10,99},2));
    const auto admission=cancel_risk.admit(50,cancel_intent).admission;
    assert(admission);
    assert(cancel_oms.add({1,1004,1,10,7,99,1,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(cancel_oms.reserve_external(51,1,1004,1,1104,1)==oms::Status::Ok);
    auto routed=cancel_intent;
    routed.risk_admission_token=admission->token;
    assert(ems::RoutePlannerV1::plan(84,routed,*admission,cancel_risk,
        cancel_oms,*required,registered,*cancel_sources,1004,1,1104));
    const contracts::ExternalCancelConfirmedV1 cancel_fact{
        {904,1,12,95,1,304,1004,1},7,5004,8004,51,
        10,1004,1,1104,99,contracts::Side::Buy,1};
    assert((*cancel_sources)[0]->append_cancel_confirmed(cancel_fact).ack==
           execution::AckLevel::BusinessApplied);
    assert(!ems::RoutePlannerV1::plan(84,routed,*admission,cancel_risk,
        cancel_oms,*required,registered,*cancel_sources,1004,1,1104));
  }
  {
    const execution::IngressStreamV1 a{1,96,13,48}, b{1,97,14,49};
    const auto registry_path=dir/"duplicate.gts";
    const auto manifest_path=dir/"duplicate.gtm";
    {
      execution::ExecutionIngressJournal first(dir/"duplicate-a.gtw",a);
      execution::ExecutionIngressJournal second(dir/"duplicate-b.gtw",b);
      execution_flow::DurableIngressSourceRegistry registry(registry_path);
      assert(first.healthy() && second.healthy());
      assert(registry.register_source(first) && registry.register_source(second));
      assert(execution_flow::DurableSourceManifestV1::publish(
          manifest_path,1,registry,{a,b}));
    }
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(registry.healthy() && manifest);
    {
      risk::DurableQuantityRiskLedgerV1 risk(
          dir/"duplicate.grk",*manifest,registry);
      oms::DurableReservationLedger oms(dir/"duplicate.omj");
      auto sources=execution_flow::open_registered_sources(registry);
      assert(risk.healthy() && oms.healthy() && sources && sources->size()==2);
      assert(risk.set_limit({1,10,99},2));
      const contracts::ExecutionIntentV1 intent{
          401,1,10,300,7,99,contracts::Side::Buy,100,1,0};
      const auto admission=risk.admit(60,intent).admission;
      assert(admission);
      assert(oms.add({1,1201,1,10,7,99,1,contracts::Side::Buy})==
             oms::Status::Ok);
      assert(oms.reserve_external(61,1,1201,1,1301,1)==oms::Status::Ok);
      auto routed=intent;
      routed.risk_admission_token=admission->token;
      const auto plan=ems::RoutePlannerV1::plan(91,routed,*admission,risk,oms,
          *manifest,registry,*sources,1201,1,1301);
      assert(plan);
      const auto original=gateway_sim::SimulatedGatewayV1::fill(
          *plan,a,1,901,6001,600,1,100);
      const auto duplicate=gateway_sim::SimulatedGatewayV1::fill(
          *plan,b,1,902,6001,600,1,100);
      assert(original && duplicate);
      assert((*sources)[0]->append(*original).ack==
             execution::AckLevel::BusinessApplied);
      assert(risk.consume_fill(admission->token,*original,*(*sources)[0])==
             risk::ConsumeStatusV1::Applied);
      assert(oms.apply_external_fill_v2(62,1,7,600,1301,6001,1)==
             oms::Status::Ok);
      const auto before=risk.discover_unreconciled(oms,*sources);
      assert(before && before->empty());
      assert((*sources)[1]->append(*duplicate).ack==
             execution::AckLevel::BusinessApplied);
      assert(!risk.discover_unreconciled(oms,*sources));
      const contracts::ExecutionIntentV1 next_intent{
          402,1,10,300,7,99,contracts::Side::Buy,100,1,0};
      const auto next=risk.admit(63,next_intent).admission;
      assert(next);
      assert(oms.add({1,1202,1,10,7,99,1,contracts::Side::Buy})==
             oms::Status::Ok);
      assert(oms.reserve_external(64,1,1202,1,1302,1)==oms::Status::Ok);
      auto next_routed=next_intent;
      next_routed.risk_admission_token=next->token;
      assert(!ems::RoutePlannerV1::plan(92,next_routed,*next,risk,oms,
          *manifest,registry,*sources,1202,1,1302));
    }
    risk::DurableQuantityRiskLedgerV1 recovered_risk(
        dir/"duplicate.grk",*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger recovered_oms(dir/"duplicate.omj");
    auto recovered_sources=execution_flow::open_registered_sources(registry);
    assert(recovered_risk.healthy() && recovered_oms.healthy() &&
           recovered_sources && recovered_sources->size()==2);
    assert(!recovered_risk.discover_unreconciled(
        recovered_oms,*recovered_sources));
  }
  std::filesystem::remove_all(dir);
}

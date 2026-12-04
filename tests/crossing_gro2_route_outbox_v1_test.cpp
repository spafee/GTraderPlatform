#include <gtrader/crossing/crossing.hpp>
#include <gtrader/ems/durable_route_outbox_v1.hpp>
#include <gtrader/ems/crossing_route_owner_v1.hpp>
#include <gtrader/ems/crossing_hold_handoff_v1.hpp>
#include <gtrader/ems/crossing_gro2_route_outbox_v1.hpp>
#include <gtrader/gateway_sim/async_simulated_gateway_v1.hpp>
#include <atomic>
#include <chrono>
#include <thread>
#include <gtrader/ems/durable_internal_pair_route_owner_v1.hpp>
#include <gtrader/execution_flow/durable_pair_recovery.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/gateway_sim/simulated_gateway_v1.hpp>
#include <gtrader/positions/position_delta_projection.hpp>
#include <gtrader/risk/external_fill_reconciler_v1.hpp>
#include <gtrader/settlement/settlement_handoff_v1.hpp>
#include <gtrader/crossing_recovery/joint_economic_handoff_v1.hpp>

#include <array>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-crossing-gro2-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto internal_path=dir/"internal.gtw";
  const auto sell_path=dir/"sell.gtw";
  const auto external_path=dir/"external.gtw";
  const auto oms_path=dir/"orders.omj";
  const auto risk_path=dir/"risk.grk";
  const auto route_path=dir/"external.gro2";
  const auto handoff_path=ems::crossing_hold_handoff_path_v1(route_path,70);
  const auto route_owner_path=dir/"external-owner.cro1";
  const auto pair_directory=dir/"pairs";
  const auto internal_route_directory=dir/"internal-routes";
  const auto pair_path=execution_flow::pair_binding_path(pair_directory,1,2);
  const auto internal_route_path=execution_flow::internal_pair_route_path(
      internal_route_directory,1,9001);
  std::filesystem::create_directories(pair_directory);
  std::filesystem::create_directories(internal_route_directory);
  const execution::IngressStreamV1 internal_stream{1,90,7,42};
  const execution::IngressStreamV1 sell_stream{1,92,7,44};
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
  const auto internal_admission=[](const execution::TradeReportV1& report) {
    return report.envelope.causation_id==9001;
  };
  const execution::TradeReportV1 buy_fill{{1,1,7,90,1,800,9001,1},
      501,1001,1,10,4001,7,99,contracts::Side::Buy,30,100};
  const execution::TradeReportV1 sell_fill{{2,1,7,92,1,800,9001,1},
      502,1002,1,20,4001,7,99,contracts::Side::Sell,30,100};
  {
    execution::ExecutionIngressJournal internal(internal_path,internal_stream,
        {},execution::IngressOpenMode::CreateIfMissing,{},internal_admission);
    execution::ExecutionIngressJournal sell_source(sell_path,sell_stream,
        {},execution::IngressOpenMode::CreateIfMissing,{},internal_admission);
    execution::ExecutionIngressJournal external(external_path,external_stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(internal.healthy() && sell_source.healthy() && external.healthy() &&
           registry.healthy());
    assert(internal.enable_strict_trade_admission());
    assert(sell_source.enable_strict_trade_admission());
    assert(registry.register_source(internal));
    assert(registry.register_source(sell_source));
    assert(registry.register_source(external));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,
        {internal_stream,sell_stream,external_stream}));
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(registry.healthy() && manifest);
  {
    oms::DurableReservationLedger oms(oms_path);
    ems::CrossingGro2RouteOutboxV1 outbox(route_path);
    ems::CrossingRouteOwnerV1 route_owner(route_owner_path);
    const auto admission_check=[&](const execution::TradeReportV1& report) {
      if (report.envelope.producer_id==internal_stream.producer_id ||
          report.envelope.producer_id==sell_stream.producer_id)
        return internal_admission(report);
      return outbox.verifies_report(70,report,external_stream,
          oms,risk_path,*manifest,registry,route_owner,pair_path,
          internal_route_path);
    };
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::CreateIfMissing,{}, {},admission_check,
        pair_directory,internal_route_directory);
    auto sources=execution_flow::open_registered_sources(registry,{},
        admission_check);
    assert(oms.healthy() && risk.healthy() && sources && sources->size()==3);
    assert(oms.add({1,1001,1,10,7,99,80,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.add({1,1002,1,20,7,99,60,contracts::Side::Sell})==
           oms::Status::Ok);
    assert(oms.reserve_pair(1,1,1001,1,1002,1,5001,5002,60)==
           oms::Status::Ok);
    const execution_flow::AdmittedPairV1 admitted{
        *proposal.proposal,1001,1,1002,1,5001,5002};
    const auto cut=registry.capture_cut();
    assert(cut);
    execution_flow::PairBindingV3 pair_binding{{{admitted,
        runtime::identity_of(buy_fill.envelope),
        runtime::identity_of(sell_fill.envelope),2},
        internal_stream.epoch,sell_stream.epoch},9001,cut->device,cut->inode,
        cut->byte_size,cut->prefix_crc32,cut->sources.size(),1,1,1,1};
    {
      ems::DurableInternalPairRouteOwnerV1 internal_route(
          execution_flow::internal_pair_route_path(internal_route_directory,1,
              pair_binding.route_decision_id));
      assert(internal_route.healthy() && internal_route.accept(pair_binding,oms,
          registry,*(*sources)[0],*(*sources)[1]));
      const auto route_cut=internal_route.capture_cut();
      assert(route_cut);
      pair_binding.route_file_device=route_cut->device;
      pair_binding.route_file_inode=route_cut->inode;
      pair_binding.route_file_bytes=route_cut->byte_size;
      pair_binding.route_file_crc32=route_cut->prefix_crc32;
      {
        execution_flow::DurablePairRecovery pair(
            execution_flow::pair_binding_path(pair_directory,
                pair_binding.scoped.pair),pair_binding);
        assert(pair.healthy() && !pair.checkpointed());
        assert((*sources)[0]->commit_raw_trade(buy_fill).status==
               execution::IngressAppendStatus::RawDurable);
        assert(!risk.discover_unreconciled(oms,*sources));
        positions::DurablePositionCheckpointV2 premature(
            dir/"premature-position.gpc2",80);
        const std::vector<const execution::ExecutionIngressJournal*>
            live_sources{(*sources)[0].get(),(*sources)[1].get(),
                (*sources)[2].get()};
        assert(!crossing_recovery::JointEconomicHandoffV1::capture(
            1,risk,oms,*manifest,registry,live_sources,premature));
        assert((*sources)[0]->classify_raw_trade().ack==
               execution::AckLevel::BusinessApplied);
        assert((*sources)[1]->commit_raw_trade(sell_fill).status==
               execution::IngressAppendStatus::RawDurable);
        assert((*sources)[1]->classify_raw_trade().ack==
               execution::AckLevel::BusinessApplied);
        assert(!risk.discover_unreconciled(oms,*sources));
        assert(pair.reconcile(oms,*(*sources)[0],*(*sources)[1],registry,
            internal_route.proof())==execution_flow::FlowStatus::Applied);
        assert(pair.checkpointed());
        assert(pair.verifies_checkpoint(oms,*(*sources)[0],*(*sources)[1],
            registry,internal_route.proof()));
      }
    {
      execution_flow::DurablePairRecovery inspected(pair_path,std::nullopt,
          execution_flow::PairOpenMode::InspectExistingReadOnly);
      assert(inspected.healthy() && inspected.checkpointed() &&
             inspected.verifies_checkpoint(oms,*(*sources)[0],
                 *(*sources)[1],registry,internal_route.proof()));
    }
    }
    const auto verified=risk.discover_unreconciled(oms,*sources);
    assert(verified && verified->empty());
    const auto saved_route=dir/"saved-pair-route.gir";
    std::filesystem::rename(internal_route_path,saved_route);
    std::filesystem::copy_file(saved_route,internal_route_path);
    assert(!risk.discover_unreconciled(oms,*sources));
    std::filesystem::remove(internal_route_path);
    std::filesystem::rename(saved_route,internal_route_path);
    const auto flip_checkpoint=[&] {
      const auto offset=static_cast<std::streamoff>(
          std::filesystem::file_size(pair_path)-12);
      std::fstream file(pair_path,std::ios::binary|std::ios::in|std::ios::out);
      assert(file);
      file.seekg(offset);
      char byte{};
      file.get(byte);
      assert(file);
      file.seekp(offset);
      file.put(static_cast<char>(static_cast<unsigned char>(byte)^1U));
      file.flush();
      assert(file);
    };
    flip_checkpoint();
    assert(!risk.discover_unreconciled(oms,*sources));
    flip_checkpoint();
    const auto restored=risk.discover_unreconciled(oms,*sources);
    assert(restored && restored->empty());
    const auto legacy_path=execution_flow::pair_binding_path(
        pair_directory,1,99);
    const execution_flow::PairBindingV1 legacy_binding{
        admitted,runtime::identity_of(buy_fill.envelope),
        runtime::identity_of(sell_fill.envelope),99};
    {
      execution_flow::DurablePairRecovery legacy(legacy_path,legacy_binding);
      assert(legacy.healthy() && !legacy.route_binding());
    }
    assert(!risk.discover_unreconciled(oms,*sources));
    const auto renamed_legacy=pair_directory/"legacy.gtb";
    std::filesystem::rename(legacy_path,renamed_legacy);
    assert(!risk.discover_unreconciled(oms,*sources));
    std::filesystem::rename(renamed_legacy,legacy_path);
    const auto parked_legacy=pair_directory/"legacy.bak";
    std::filesystem::rename(legacy_path,parked_legacy);
    assert(!risk.discover_unreconciled(oms,*sources));
    std::filesystem::rename(parked_legacy,legacy_path);
    std::filesystem::remove(legacy_path);
    assert(risk.discover_unreconciled(oms,*sources));
    assert(oms.reserve_external(6,1,1001,1,6001,21)==
           oms::Status::NoCapacity);
    assert(oms.reserve_external(6,1,1001,1,6001,20)==
           oms::Status::IdempotencyConflict);
    assert(oms.reserve_crossing_external(7,1,1001,1,6002,20,
        oms::ExternalRouteKindV1::Gro2,70)==oms::Status::Ok);
    assert(risk.set_limit({1,10,99},20));
    auto residual=buy;
    residual.open_quantity_lots=20;
    residual.risk_admission_token=0;
    const auto admission=risk.admit(1,residual).admission;
    assert(admission);
    residual.risk_admission_token=admission->token;
    assert(route_owner.choose(1,6002,ems::CrossingRouteKindV1::Gro2,70)==
        ems::CrossingRouteChoiceStatusV1::Chosen);
    const auto route_witness=route_owner.capture(1,6002);
    assert(route_witness);
    const ems::CrossingGro2RouteInputV1 input{70,1001,1,6002,4001,
        residual,*admission,external_stream,*route_witness,pair_path,
        internal_route_path};
    assert(outbox.enqueue_ready(input,risk,oms,*manifest,registry,*sources,
        route_owner)==ems::Gro2ReadyStatusV1::Appended);
    assert(outbox.enqueue_ready(input,risk,oms,*manifest,registry,*sources,
        route_owner)==ems::Gro2ReadyStatusV1::Replay);
    auto wrong_input=input;
    wrong_input.external_stream.producer_id++;
    assert(outbox.enqueue_ready(wrong_input,risk,oms,*manifest,registry,
        *sources,route_owner)==ems::Gro2ReadyStatusV1::Conflict);
    wrong_input=input;
    wrong_input.plan_id=71;
    assert(outbox.enqueue_ready(wrong_input,risk,oms,*manifest,registry,
        *sources,route_owner)==ems::Gro2ReadyStatusV1::Unavailable);
    assert(!outbox.unknown(71));
    assert(!outbox.verifies_unknown(70,oms,risk_path,*manifest,registry,
        route_owner,pair_path,internal_route_path));
    ems::GatewayClaimQueueV1 unobserved(1);
    assert(unobserved.bind_producer() && unobserved.bind_consumer(4001));
    assert(outbox.claim_fresh(input,risk,oms,*manifest,registry,*sources,
        route_owner,unobserved)==ems::Gro2ClaimStatusV1::Unavailable);
    assert(outbox.unknown(70)==false && unobserved.pending()==0);
    ems::GatewayClaimQueueV1 queue(1);
    std::atomic<bool> pause{true};
    gateway_sim::AsyncSimulatedGatewayV1 gateway(queue,1,&pause,nullptr,
        nullptr,4001);
    assert(gateway.start()==gateway_sim::AsyncGatewayStartStatusV1::Ready);
    assert(gateway.bind_response_owner());
    std::atomic<ems::Gro2ClaimStatusV1> claim_status{
        ems::Gro2ClaimStatusV1::Unavailable};
    std::thread producer([&] {
      assert(queue.bind_producer());
      claim_status.store(outbox.claim_recovered(input,risk,oms,*manifest,
          registry,*sources,route_owner,queue),std::memory_order_release);
    });
    producer.join();
    assert(claim_status.load(std::memory_order_acquire)==
        ems::Gro2ClaimStatusV1::Claimed);
    assert(outbox.verifies_unknown(70,oms,risk_path,*manifest,registry,
        route_owner,pair_path,internal_route_path));
    assert(queue.pending()==1);
    pause.store(false,std::memory_order_release);
    const auto deadline=std::chrono::steady_clock::now()+
        std::chrono::seconds(5);
    std::optional<gateway_sim::AsyncGatewayResponseV1> consumed;
    while (!consumed && std::chrono::steady_clock::now()<deadline) {
      consumed=gateway.try_poll();
      if (!consumed) std::this_thread::yield();
    }
    assert(consumed && consumed->plan.plan_id==70 &&
        consumed->plan.expected_venue_session_id==4001);
    gateway.stop();
    const auto report=gateway_sim::SimulatedGatewayV1::fill_crossing(
        consumed->plan,external_stream,1,1,701,4001,10,100,
        outbox,oms,risk,route_owner,registry,*manifest,pair_path,
        internal_route_path);
    assert(report && outbox.verifies_report(70,*report,external_stream,oms,
        risk_path,*manifest,registry,route_owner,pair_path,
        internal_route_path));
    auto wrong=*report;
    wrong.venue_session_id=4002;
    assert(!outbox.verifies_report(70,wrong,external_stream,oms,risk_path,
        *manifest,registry,route_owner,pair_path,internal_route_path));
    wrong=*report;
    wrong.price_ticks=111;
    assert(!outbox.verifies_report(70,wrong,external_stream,oms,risk_path,
        *manifest,registry,route_owner,pair_path,internal_route_path));
    auto wrong_stream=external_stream;
    wrong_stream.producer_id++;
    assert(!outbox.verifies_report(70,*report,wrong_stream,oms,risk_path,
        *manifest,registry,route_owner,pair_path,internal_route_path));
    const auto saved_external=dir/"saved-external.gtw";
    std::filesystem::rename(external_path,saved_external);
    std::filesystem::copy_file(saved_external,external_path);
    assert(!outbox.verifies_unknown(70,oms,risk_path,*manifest,registry,
        route_owner,pair_path,internal_route_path));
    std::filesystem::remove(external_path);
    std::filesystem::rename(saved_external,external_path);
    const auto saved_oms=dir/"saved-orders.omj";
    std::filesystem::rename(oms_path,saved_oms);
    std::filesystem::copy_file(saved_oms,oms_path);
    assert(!gateway_sim::SimulatedGatewayV1::fill_crossing(
        consumed->plan,external_stream,1,1,701,4001,10,100,
        outbox,oms,risk,route_owner,registry,*manifest,pair_path,
        internal_route_path));
    assert(!outbox.verifies_report(70,*report,external_stream,oms,risk_path,
        *manifest,registry,route_owner,pair_path,internal_route_path));
    std::filesystem::remove(oms_path);
    std::filesystem::rename(saved_oms,oms_path);
    assert(outbox.verifies_report(70,*report,external_stream,oms,risk_path,
        *manifest,registry,route_owner,pair_path,internal_route_path));
    const std::array<std::filesystem::path,8> protected_paths{
        risk_path,registry_path,manifest_path,pair_path,internal_route_path,
        internal_path,sell_path,handoff_path};
    for (std::size_t i=0;i<protected_paths.size();++i) {
      const auto saved=dir/("saved-proof-"+std::to_string(i));
      const auto& path=protected_paths[i];
      std::filesystem::rename(path,saved);
      std::filesystem::copy_file(saved,path);
      assert(!outbox.verifies_unknown(70,oms,risk_path,*manifest,registry,
          route_owner,pair_path,internal_route_path));
      std::filesystem::remove(path);
      std::filesystem::rename(saved,path);
      assert(outbox.verifies_unknown(70,oms,risk_path,*manifest,registry,
          route_owner,pair_path,internal_route_path));
    }
    assert(handoff_path==ems::crossing_hold_handoff_path_v1(route_path,70));
    sources.reset();
    execution::ExecutionIngressJournal external(external_path,external_stream,
        {},execution::IngressOpenMode::RecoverExisting,{},admission_check);
    assert(external.healthy() && external.enable_strict_trade_admission());
    assert(external.commit_raw_trade(*report).status==
        execution::IngressAppendStatus::RawDurable);
    {
      execution::ExecutionIngressJournal buy_source(internal_path,
          internal_stream,{},execution::IngressOpenMode::RecoverExisting,{},
          admission_check);
      execution::ExecutionIngressJournal sell_source(sell_path,sell_stream,
          {},execution::IngressOpenMode::RecoverExisting,{},admission_check);
      assert(buy_source.healthy() && sell_source.healthy());
      const std::vector<const execution::ExecutionIngressJournal*> raw_sources{
          &buy_source,&sell_source,&external};
      const std::vector<crossing_recovery::CrossingRoutePublicationV1> routes{
          {1,6002,70,nullptr,&route_owner,pair_path,internal_route_path,
              &outbox}};
      positions::DurablePositionCheckpointV2 early(dir/"raw-pending.gpc2",79);
      assert(!crossing_recovery::JointEconomicHandoffV1::capture(1,risk,oms,
          *manifest,registry,raw_sources,early,routes));
    }
    assert(external.classify_raw_trade().ack==
        execution::AckLevel::BusinessApplied);
    assert(risk::ExternalFillReconcilerV1::apply(risk,oms,external,
        admission->token,6002,30,*report)==
        risk::FillReconcileStatusV1::Applied);
    const auto after_first=oms.snapshot_hold(1,6002);
    assert(after_first && after_first->lots==10);
    assert(oms.request_cancel_external(40,1,6002)==oms::Status::Ok);
    const auto pending=oms.snapshot_hold(1,6002);
    assert(pending && pending->cancel_pending && pending->lots==10);
    const auto late=gateway_sim::SimulatedGatewayV1::fill_crossing(
        consumed->plan,external_stream,2,2,702,4001,10,100,
        outbox,oms,risk,route_owner,registry,*manifest,pair_path,
        internal_route_path);
    assert(late && admission_check(*late));
    assert(external.commit_raw_trade(*late).status==
        execution::IngressAppendStatus::RawDurable);
    assert(external.classify_raw_trade().ack==
        execution::AckLevel::BusinessApplied);
    assert(risk::ExternalFillReconcilerV1::apply(risk,oms,external,
        admission->token,6002,41,*late)==
        risk::FillReconcileStatusV1::Applied);
    const auto final_order=oms.snapshot(1,1001);
    assert(final_order && final_order->executed==50 &&
        final_order->external==0);
    execution::ExecutionIngressJournal buy_source(internal_path,
        internal_stream,{},execution::IngressOpenMode::RecoverExisting,{},
        admission_check);
    execution::ExecutionIngressJournal sell_source(sell_path,sell_stream,
        {},execution::IngressOpenMode::RecoverExisting,{},admission_check);
    assert(buy_source.healthy() && sell_source.healthy());
    const std::vector<const execution::ExecutionIngressJournal*> live_sources{
        &buy_source,&sell_source,&external};
    const std::vector<crossing_recovery::CrossingRoutePublicationV1> routes{
        {1,6002,70,nullptr,&route_owner,pair_path,internal_route_path,
            &outbox}};
    positions::DurablePositionCheckpointV2 checkpoint(dir/"position.gpc2",80);
    assert(!crossing_recovery::JointEconomicHandoffV1::capture(1,risk,oms,
        *manifest,registry,live_sources,checkpoint));
    assert(crossing_recovery::JointEconomicHandoffV1::capture(1,risk,oms,
        *manifest,registry,live_sources,checkpoint,routes));
    assert(crossing_recovery::JointEconomicHandoffV1::read(risk,oms,
        *manifest,registry,live_sources,checkpoint,routes));
  }
  {
    ems::CrossingGro2RouteOutboxV1 outbox(route_path,
        ems::Gro2WalOpenModeV1::RecoverExisting);
    ems::CrossingRouteOwnerV1 route_owner(route_owner_path,
        ems::CrossingRouteOwnerOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    assert(outbox.healthy() && route_owner.healthy() && oms.healthy() &&
        outbox.unknown(70)==true);
    assert(outbox.verifies_unknown(70,oms,risk_path,*manifest,registry,
        route_owner,pair_path,internal_route_path));
    const execution::TradeReportV1 historical{{1,1,7,91,1,70,70,1},
        701,1001,1,10,4001,7,99,contracts::Side::Buy,10,100};
    assert(outbox.verifies_report(70,historical,external_stream,oms,risk_path,
        *manifest,registry,route_owner,pair_path,internal_route_path));
  }
  std::filesystem::remove_all(dir);
}

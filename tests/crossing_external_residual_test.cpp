#include <gtrader/crossing/crossing.hpp>
#include <gtrader/ems/durable_route_outbox_v1.hpp>
#include <gtrader/ems/crossing_route_owner_v1.hpp>
#include <gtrader/ems/crossing_hold_handoff_v1.hpp>
#include <gtrader/ems/durable_internal_pair_route_owner_v1.hpp>
#include <gtrader/execution_flow/durable_pair_recovery.hpp>
#include <gtrader/execution_flow/legacy_pair_migration_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/gateway_sim/simulated_gateway_v1.hpp>
#include <gtrader/positions/position_delta_projection.hpp>
#include <gtrader/risk/external_fill_reconciler_v1.hpp>
#include <gtrader/risk/durable_risk_consumer_checkpoint_v1.hpp>
#include <gtrader/settlement/settlement_handoff_v1.hpp>
#include <gtrader/crossing_recovery/joint_economic_handoff_v1.hpp>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>

int main(int argc,char* argv[]) {
  using namespace gtrader;
  const std::string_view scenario=argc==2 ? argv[1] : "";
  const bool shared_source=scenario=="migrated-shared-source";
  const bool truncate_attachment=scenario=="migrated-truncated-attachment";
  const bool migrated=shared_source || truncate_attachment || scenario=="migrated";
  assert(argc==1 || migrated);
  const std::size_t source_count=shared_source ? 2U : 3U;
  std::string pattern="/tmp/gtrader-crossing-residual-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto internal_path=dir/"internal.gtw";
  const auto sell_path=shared_source ? internal_path : dir/"sell.gtw";
  const auto external_path=dir/"external.gtw";
  const auto oms_path=dir/"orders.omj";
  const auto risk_path=dir/"risk.grk";
  const auto route_path=dir/"external.gro";
  const auto handoff_path=ems::crossing_hold_handoff_path_v1(route_path,70);
  const auto route_owner_path=dir/"external-owner.cro1";
  const auto pair_directory=dir/"pairs";
  const auto internal_route_directory=dir/"internal-routes";
  const auto legacy_inventory_path=dir/"legacy.lpq";
  const auto migration_directory=migrated ? dir/"migrations" :
      std::filesystem::path{};
  const auto pair_path=execution_flow::pair_binding_path(pair_directory,1,2);
  const auto internal_route_path=execution_flow::internal_pair_route_path(
      internal_route_directory,1,9001);
  std::filesystem::create_directories(pair_directory);
  std::filesystem::create_directories(internal_route_directory);
  const execution::IngressStreamV1 internal_stream{1,90,7,42};
  if (migrated) assert(std::filesystem::create_directory(migration_directory));
  const execution::IngressStreamV1 sell_stream=shared_source ? internal_stream :
      execution::IngressStreamV1{1,92,7,44};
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
  const execution::TradeReportV1 sell_fill{{2,1,7,sell_stream.producer_id,
      shared_source ? 2U : 1U,800,9001,1},
      502,1002,1,20,4001,7,99,contracts::Side::Sell,30,100};
  const auto open_sell=[&](auto mode,const auto& admission) {
    return shared_source ? nullptr :
        std::make_unique<execution::ExecutionIngressJournal>(sell_path,sell_stream,
            std::function<int(int)>{},mode,
            std::optional<execution::IngressFileIdentityV1>{},admission);
  };
  const auto source_pointers=[](const auto& sources) {
    std::vector<const execution::ExecutionIngressJournal*> views;
    for (const auto& source:sources) views.push_back(source.get());
    return views;
  };
  {
    execution::ExecutionIngressJournal internal(internal_path,internal_stream,
        {},execution::IngressOpenMode::CreateIfMissing,{},internal_admission);
    auto sell_source=open_sell(
        execution::IngressOpenMode::CreateIfMissing,internal_admission);
    execution::ExecutionIngressJournal external(external_path,external_stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(internal.healthy() && external.healthy() && registry.healthy());
    assert(internal.enable_strict_trade_admission());
    assert(registry.register_source(internal));
    if (sell_source) {
      assert(sell_source->enable_strict_trade_admission());
      assert(registry.register_source(*sell_source));
    }
    assert(registry.register_source(external));
    const auto streams=shared_source ? std::vector{internal_stream,external_stream} :
        std::vector{internal_stream,sell_stream,external_stream};
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,streams));
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(registry.healthy() && manifest);
  {
    execution_flow::LegacyPairQuarantineV1 empty_inventory(
        legacy_inventory_path);
    assert(empty_inventory.healthy());
  }
  {
    oms::DurableReservationLedger oms(oms_path);
    const auto displaced_route=dir/"displaced-at-attachment.gir";
    bool revoke_during_attachment=false;
    bool route_revoked=false;
    bool truncate_during_attachment=false;
    bool attachment_truncated=false;
    off_t last_synced_size{};
    std::optional<ems::DurableRouteOutboxV1> writer(std::in_place,
        route_path,ems::OutboxOpenModeV1::CreateIfMissing,[&](int fd) {
          if (truncate_during_attachment && std::filesystem::exists(handoff_path)) {
            assert(::ftruncate(fd,last_synced_size)==0);
            truncate_during_attachment=false;
            attachment_truncated=true;
          }
          if (revoke_during_attachment && std::filesystem::exists(handoff_path)) {
            std::filesystem::rename(internal_route_path,displaced_route);
            std::filesystem::copy_file(displaced_route,internal_route_path);
            revoke_during_attachment=false;
            route_revoked=true;
          }
          last_synced_size=::lseek(fd,0,SEEK_END);
          assert(last_synced_size>0);
          return ::fsync(fd);
        });
    auto& outbox=*writer;
    ems::CrossingRouteOwnerV1 route_owner(route_owner_path);
    const auto admission_check=[&](const execution::TradeReportV1& report) {
      if (report.envelope.producer_id==internal_stream.producer_id ||
          report.envelope.producer_id==sell_stream.producer_id)
        return internal_admission(report);
      return outbox.verifies_crossing_report(70,report,external_stream,
          oms,route_owner,risk_path,registry,*manifest,pair_path,
          internal_route_path);
    };
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::CreateIfMissing,{}, {},admission_check,
        pair_directory,internal_route_directory,legacy_inventory_path,
        migration_directory);
    auto sources=execution_flow::open_registered_sources(registry,{},
        admission_check);
    assert(oms.healthy() && risk.healthy() && sources &&
           sources->size()==source_count);
    auto& buy_ingress=*(*sources)[0];
    auto& sell_ingress=shared_source ? buy_ingress : *(*sources)[1];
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
          registry,buy_ingress,sell_ingress));
      const auto route_cut=internal_route.capture_cut();
      assert(route_cut);
      pair_binding.route_file_device=route_cut->device;
      pair_binding.route_file_inode=route_cut->inode;
      pair_binding.route_file_bytes=route_cut->byte_size;
      pair_binding.route_file_crc32=route_cut->prefix_crc32;
      {
        auto pair=shared_source
            ? std::make_unique<execution_flow::DurablePairRecovery>(
                pair_path,pair_binding.scoped.pair)
            : migrated
            ? std::make_unique<execution_flow::DurablePairRecovery>(
                pair_path,pair_binding.scoped)
            : std::make_unique<execution_flow::DurablePairRecovery>(
                pair_path,pair_binding);
        assert(pair->healthy() && !pair->checkpointed());
        assert(buy_ingress.commit_raw_trade(buy_fill).status==
               execution::IngressAppendStatus::RawDurable);
        assert(!risk.discover_unreconciled(oms,*sources));
        positions::DurablePositionCheckpointV2 premature(
            dir/"premature-position.gpc2",80);
        const auto live_sources=source_pointers(*sources);
        assert(!crossing_recovery::JointEconomicHandoffV1::capture(
            1,risk,oms,*manifest,registry,live_sources,premature));
        assert(buy_ingress.classify_raw_trade().ack==
               execution::AckLevel::BusinessApplied);
        assert(sell_ingress.commit_raw_trade(sell_fill).status==
               execution::IngressAppendStatus::RawDurable);
        assert(sell_ingress.classify_raw_trade().ack==
               execution::AckLevel::BusinessApplied);
        assert(!risk.discover_unreconciled(oms,*sources));
        const auto result=shared_source ? pair->reconcile(oms,buy_ingress) :
            migrated ? pair->reconcile(oms,buy_ingress,sell_ingress) :
              pair->reconcile(oms,buy_ingress,sell_ingress,registry,internal_route.proof());
        assert(result==execution_flow::FlowStatus::Applied && pair->checkpointed());
      }
      if (migrated) {
        execution_flow::LegacyPairQuarantineV1 inventory(legacy_inventory_path);
        assert(inventory.quarantine(pair_path)==
               execution_flow::LegacyPairQuarantineStatusV1::Appended);
      }
      execution_flow::DurablePairRecovery inspected(pair_path,std::nullopt,
          execution_flow::PairOpenMode::InspectExistingReadOnly);
      assert(inspected.healthy() && inspected.checkpointed());
      if (migrated) {
        execution_flow::LegacyPairQuarantineReaderV1 inventory(legacy_inventory_path);
        assert(execution_flow::persist_legacy_pair_migration(migration_directory,
            inspected,inventory,pair_binding,oms,buy_ingress,sell_ingress,
            registry,internal_route.proof())==
            execution_flow::LegacyPairMigrationStatusV1::Published);
      } else {
        assert(inspected.verifies_checkpoint(
            oms,buy_ingress,sell_ingress,registry,internal_route.proof()));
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
    const auto live_sources=source_pointers(*sources);
    const auto structured=risk.discover_unreconciled_sources(oms,live_sources);
    assert(structured.status==risk::RiskSourceDiscoveryStatusV1::Ready);
    assert(structured.pending_fills.empty() &&
           structured.pending_cancels.empty() &&
           structured.legacy_blockers.empty());
    if (!migrated) {
      const auto legacy_path=execution_flow::pair_binding_path(
          pair_directory,1,99);
      const execution_flow::PairBindingV1 legacy_binding{
          admitted,runtime::identity_of(buy_fill.envelope),
          runtime::identity_of(sell_fill.envelope),99};
      {
        execution_flow::DurablePairRecovery legacy(legacy_path,legacy_binding);
        assert(legacy.healthy() && !legacy.route_binding());
      }
      const auto legacy_v2_path=execution_flow::pair_binding_path(
          pair_directory,1,98);
      const execution_flow::PairBindingV2 legacy_v2_binding{
          {admitted,runtime::identity_of(buy_fill.envelope),
           runtime::identity_of(sell_fill.envelope),98},
          internal_stream.epoch,sell_stream.epoch};
      {
        execution_flow::DurablePairRecovery legacy_v2(legacy_v2_path,
            legacy_v2_binding);
        assert(legacy_v2.healthy() && !legacy_v2.route_binding());
      }
      assert(!risk.discover_unreconciled(oms,*sources));
      {
        execution_flow::LegacyPairQuarantineV1 inventory(legacy_inventory_path);
        assert(inventory.healthy());
        assert(inventory.quarantine(legacy_path)==
               execution_flow::LegacyPairQuarantineStatusV1::Appended);
        assert(inventory.quarantine(legacy_v2_path)==
               execution_flow::LegacyPairQuarantineStatusV1::Appended);
      }
      const auto quarantined=risk.discover_unreconciled_sources(oms,live_sources);
      assert(quarantined.status==
             risk::RiskSourceDiscoveryStatusV1::NeedsReconciliation);
      assert(quarantined.pending_fills.empty() &&
             quarantined.pending_cancels.empty() &&
             quarantined.legacy_blockers.size()==2);
      assert(quarantined.legacy_blockers[0].original_path==legacy_path &&
             quarantined.legacy_blockers[1].original_path==legacy_v2_path);
      assert(quarantined.legacy_blockers[0].pair_version==1 &&
             quarantined.legacy_blockers[1].pair_version==2);
      assert(quarantined.legacy_blockers[0].disposition==
                 execution_flow::LegacyPairDispositionV1::NeedsReconciliation &&
             quarantined.legacy_blockers[1].disposition==
                 execution_flow::LegacyPairDispositionV1::NeedsReconciliation);
      assert(!risk.discover_unreconciled(oms,*sources));
      assert(!risk.discover_unreconciled_cancels(oms,*sources));
      risk::DurableRiskConsumerCheckpointV1 blocked_risk_cut(
          dir/"blocked-risk.grcp",71);
      assert(!blocked_risk_cut.capture(*manifest,registry,risk,oms,live_sources,{}));
      assert(!blocked_risk_cut.validated_checkpoint_file_cut());
      positions::DurablePositionCheckpointV2 blocked_position_cut(
          dir/"blocked-position.gpc2",72);
      assert(!crossing_recovery::JointEconomicHandoffV1::capture(1,risk,oms,
          *manifest,registry,live_sources,blocked_position_cut));
      const auto saved_inventory=dir/"saved-legacy.lpq";
      std::filesystem::rename(legacy_inventory_path,saved_inventory);
      const auto inventory_missing=risk.discover_unreconciled_sources(
          oms,live_sources);
      assert(inventory_missing.status==
             risk::RiskSourceDiscoveryStatusV1::EvidenceUnavailable);
      assert(inventory_missing.pending_fills.empty() &&
             inventory_missing.pending_cancels.empty() &&
             inventory_missing.legacy_blockers.empty());
      std::filesystem::rename(saved_inventory,legacy_inventory_path);
      std::filesystem::remove(legacy_path);
      std::filesystem::remove(legacy_v2_path);
      std::filesystem::remove(legacy_inventory_path);
      const auto inventory_missing_without_legacy=
          risk.discover_unreconciled_sources(oms,live_sources);
      assert(inventory_missing_without_legacy.status==
             risk::RiskSourceDiscoveryStatusV1::EvidenceUnavailable);
      {
        execution_flow::LegacyPairQuarantineV1 empty_inventory(
            legacy_inventory_path);
        assert(empty_inventory.healthy());
      }
      const auto v3_only=risk.discover_unreconciled_sources(oms,live_sources);
      assert(v3_only.status==risk::RiskSourceDiscoveryStatusV1::Ready);
      assert(risk.discover_unreconciled(oms,*sources));
    }
    assert(oms.reserve_external(6,1,1001,1,6001,21)==
           oms::Status::NoCapacity);
    assert(oms.reserve_external(6,1,1001,1,6001,20)==
           oms::Status::IdempotencyConflict);
    assert(oms.reserve_crossing_external(7,1,1001,1,6002,20,
        oms::ExternalRouteKindV1::Gro1,70)==
           oms::Status::Ok);
    const auto before=oms.snapshot(1,1001);
    assert(before && before->internal==30 && before->external==20 &&
           before->executed==30 && before->available()==0);

    assert(risk.set_limit({1,10,99},20));
    auto residual=buy;
    residual.open_quantity_lots=20;
    residual.risk_admission_token=0;
    const auto admission=risk.admit(1,residual).admission;
    assert(admission);
    residual.risk_admission_token=admission->token;
    assert(outbox.healthy());
    assert(route_owner.choose(1,6002,ems::CrossingRouteKindV1::Gro1,70)==
           ems::CrossingRouteChoiceStatusV1::Chosen);
    const auto route_witness=route_owner.capture(1,6002);
    assert(route_witness);
    assert(route_owner.choose(1,6002,ems::CrossingRouteKindV1::Gro2,71)==
           ems::CrossingRouteChoiceStatusV1::Unavailable);
    assert(outbox.enqueue(70,residual,*admission,risk,oms,*manifest,
        registry,*sources,1001,1,6002)==
        ems::OutboxEnqueueStatusV1::Unavailable);
    assert(outbox.enqueue_crossing(70,residual,*admission,risk,oms,*manifest,
        registry,*sources,1001,1,6002,route_owner,*route_witness)==
           ems::OutboxEnqueueStatusV1::Ready);
    assert(outbox.bind_expected_session(70,4001,external_stream,*manifest,
        registry)==ems::OutboxEnqueueStatusV1::Ready);
    assert(outbox.claim(70,risk,oms,*manifest,registry,*sources).status==
           ems::OutboxClaimStatusV1::Unavailable);
    const auto saved_owner=dir/"saved-route-owner.cro1";
    std::filesystem::rename(route_owner_path,saved_owner);
    std::filesystem::copy_file(saved_owner,route_owner_path);
    assert(outbox.claim_crossing(70,risk,oms,*manifest,registry,*sources,
        route_owner,*route_witness,pair_path,internal_route_path).status==
        ems::OutboxClaimStatusV1::Unavailable);
    assert(outbox.state(70)==ems::RouteHandoffStateV1::Ready);
    std::filesystem::remove(route_owner_path);
    std::filesystem::rename(saved_owner,route_owner_path);
    if (truncate_attachment) {
      truncate_during_attachment=true;
      const auto failed=outbox.claim_crossing(70,risk,oms,*manifest,registry,
          *sources,route_owner,*route_witness,pair_path,internal_route_path);
      assert(attachment_truncated && failed.status==ems::OutboxClaimStatusV1::IoError &&
             !failed.plan && !outbox.healthy());
      writer.reset();
      {
        ems::DurableRouteOutboxV1 recovered(route_path,
            ems::OutboxOpenModeV1::RecoverExisting);
        assert(recovered.state(70)==ems::RouteHandoffStateV1::Ready);
        const auto retry=recovered.claim_crossing(70,risk,oms,*manifest,registry,
            *sources,route_owner,*route_witness,pair_path,internal_route_path);
        assert(retry.status==ems::OutboxClaimStatusV1::Claimed && retry.plan);
        const auto replay=recovered.claim_crossing(70,risk,oms,*manifest,registry,
            *sources,route_owner,*route_witness,pair_path,internal_route_path);
        assert(replay.status==ems::OutboxClaimStatusV1::Unknown && !replay.plan);
      }
      std::filesystem::remove_all(dir);
      return 0;
    }
    revoke_during_attachment=true;
    const auto revoked=outbox.claim_crossing(70,risk,oms,*manifest,registry,
        *sources,route_owner,*route_witness,pair_path,internal_route_path);
    assert(route_revoked && revoked.status==ems::OutboxClaimStatusV1::Unavailable &&
           !revoked.plan);
    assert(outbox.state(70)==ems::RouteHandoffStateV1::Ready);
    std::filesystem::remove(internal_route_path);
    std::filesystem::rename(displaced_route,internal_route_path);
    const auto claim=outbox.claim_crossing(70,risk,oms,*manifest,registry,
        *sources,route_owner,*route_witness,pair_path,internal_route_path);
    assert(claim.status==ems::OutboxClaimStatusV1::Claimed && claim.plan);
    if (migrated) {
      // An unrelated inventory append preserves the claimed LPQ prefix.
      const auto unrelated_path=dir/"unrelated-pair.gtb";
      auto unrelated=pair_binding.scoped.pair;
      unrelated.command_id=99;
      {
        execution_flow::DurablePairRecovery unproven(unrelated_path,unrelated);
        assert(unproven.healthy());
      }
      execution_flow::LegacyPairQuarantineV1 inventory(legacy_inventory_path);
      assert(inventory.quarantine(unrelated_path)==
             execution_flow::LegacyPairQuarantineStatusV1::Appended);
    }
    sources.reset();

    execution::ExecutionIngressJournal external(external_path,external_stream,
        {},execution::IngressOpenMode::RecoverExisting,{},admission_check);
    assert(external.healthy() && external.enable_strict_trade_admission());
    for (std::uint64_t part=0;part<2;++part) {
      const auto report=gateway_sim::SimulatedGatewayV1::fill_crossing(
          *claim.plan,external_stream,part+1,part+1,701+part,4001,10,100,
          outbox,oms,risk,route_owner,registry,*manifest,pair_path,
          internal_route_path);
      assert(report && admission_check(*report));
      assert(!outbox.verifies_report(70,*report,external_stream));
      if (part==0) {
        std::vector<std::filesystem::path> route_paths{external_path};
        if (migrated) {
          route_paths.push_back(legacy_inventory_path);
          route_paths.push_back(execution_flow::legacy_pair_migration_record_path(
              migration_directory,1,2));
        }
        for (const auto& path:route_paths) {
          const auto saved=dir/"saved-route-proof";
          std::filesystem::rename(path,saved);
          std::filesystem::copy_file(saved,path);
          assert(!admission_check(*report));
          assert(!gateway_sim::SimulatedGatewayV1::fill_crossing(
              *claim.plan,external_stream,part+1,part+1,701+part,4001,10,100,
              outbox,oms,risk,route_owner,registry,*manifest,pair_path,
              internal_route_path));
          std::filesystem::remove(path);
          std::filesystem::rename(saved,path);
          assert(admission_check(*report));
        }
        if (migrated) {
          const auto length=std::filesystem::file_size(legacy_inventory_path);
          { std::ofstream damaged(legacy_inventory_path,std::ios::app);
            damaged << "torn"; }
          assert(!admission_check(*report));
          std::filesystem::resize_file(legacy_inventory_path,length);
          assert(admission_check(*report));
        }
        const auto saved_oms=dir/"saved-orders.omj";
        std::filesystem::rename(oms_path,saved_oms);
        std::filesystem::copy_file(saved_oms,oms_path);
        assert(!admission_check(*report));
        assert(!gateway_sim::SimulatedGatewayV1::fill_crossing(
            *claim.plan,external_stream,part+1,part+1,701+part,4001,10,100,
            outbox,oms,risk,route_owner,registry,*manifest,pair_path,
            internal_route_path));
        std::filesystem::remove(oms_path);
        std::filesystem::rename(saved_oms,oms_path);
        assert(admission_check(*report));
        const auto saved_risk=dir/"saved-risk.grk";
        std::filesystem::rename(risk_path,saved_risk);
        std::filesystem::copy_file(saved_risk,risk_path);
        assert(!admission_check(*report));
        assert(!gateway_sim::SimulatedGatewayV1::fill_crossing(
            *claim.plan,external_stream,part+1,part+1,701+part,4001,10,100,
            outbox,oms,risk,route_owner,registry,*manifest,pair_path,
            internal_route_path));
        std::filesystem::remove(risk_path);
        std::filesystem::rename(saved_risk,risk_path);
        assert(admission_check(*report));
        const auto saved_registry=dir/"saved-sources.gts";
        std::filesystem::rename(registry_path,saved_registry);
        std::filesystem::copy_file(saved_registry,registry_path);
        assert(!admission_check(*report));
        std::filesystem::remove(registry_path);
        std::filesystem::rename(saved_registry,registry_path);
        assert(admission_check(*report));
        const auto saved_manifest=dir/"saved-sources.gtm";
        std::filesystem::rename(manifest_path,saved_manifest);
        std::filesystem::copy_file(saved_manifest,manifest_path);
        assert(!admission_check(*report));
        std::filesystem::remove(manifest_path);
        std::filesystem::rename(saved_manifest,manifest_path);
        assert(admission_check(*report));
        const auto saved_pair=dir/"saved-pair.gtb";
        std::filesystem::rename(pair_path,saved_pair);
        std::filesystem::copy_file(saved_pair,pair_path);
        assert(!admission_check(*report));
        std::filesystem::remove(pair_path);
        std::filesystem::rename(saved_pair,pair_path);
        assert(admission_check(*report));
        const auto saved_internal_route=dir/"saved-internal-route.gir";
        std::filesystem::rename(internal_route_path,saved_internal_route);
        std::filesystem::copy_file(saved_internal_route,internal_route_path);
        assert(!admission_check(*report));
        std::filesystem::remove(internal_route_path);
        std::filesystem::rename(saved_internal_route,internal_route_path);
        assert(admission_check(*report));
        const auto saved_buy_source=dir/"saved-internal.gtw";
        std::filesystem::rename(internal_path,saved_buy_source);
        std::filesystem::copy_file(saved_buy_source,internal_path);
        assert(!admission_check(*report));
        std::filesystem::remove(internal_path);
        std::filesystem::rename(saved_buy_source,internal_path);
        assert(admission_check(*report));
        const auto saved_sell_source=dir/"saved-sell.gtw";
        std::filesystem::rename(sell_path,saved_sell_source);
        std::filesystem::copy_file(saved_sell_source,sell_path);
        assert(!admission_check(*report));
        std::filesystem::remove(sell_path);
        std::filesystem::rename(saved_sell_source,sell_path);
        assert(admission_check(*report));
        const auto flip_source_byte=[&](const std::filesystem::path& path) {
          std::fstream file(path,std::ios::binary|std::ios::in|std::ios::out);
          assert(file);
          file.seekg(12);
          char byte{};
          file.get(byte);
          assert(file);
          file.seekp(12);
          file.put(static_cast<char>(static_cast<unsigned char>(byte)^1U));
          file.flush();
          assert(file);
        };
        flip_source_byte(internal_path);
        assert(!admission_check(*report));
        flip_source_byte(internal_path);
        assert(admission_check(*report));
        flip_source_byte(sell_path);
        assert(!admission_check(*report));
        flip_source_byte(sell_path);
        assert(admission_check(*report));
        const auto saved_handoff=dir/"saved-crossing.chh1";
        std::filesystem::rename(handoff_path,saved_handoff);
        std::filesystem::copy_file(saved_handoff,handoff_path);
        assert(!admission_check(*report));
        std::filesystem::remove(handoff_path);
        std::filesystem::rename(saved_handoff,handoff_path);
        assert(admission_check(*report));
        std::filesystem::rename(route_owner_path,saved_owner);
        std::filesystem::copy_file(saved_owner,route_owner_path);
        assert(!admission_check(*report));
        assert(!gateway_sim::SimulatedGatewayV1::fill_crossing(
            *claim.plan,external_stream,part+1,part+1,701+part,4001,10,100,
            outbox,oms,risk,route_owner,registry,*manifest,pair_path,
            internal_route_path));
        std::filesystem::remove(route_owner_path);
        std::filesystem::rename(saved_owner,route_owner_path);
        assert(admission_check(*report));
      }
      assert(external.commit_raw_trade(*report).status==
             execution::IngressAppendStatus::RawDurable);
      assert(external.classify_raw_trade().ack==
             execution::AckLevel::BusinessApplied);
      {
        execution::ExecutionIngressJournal buy_source(internal_path,
            internal_stream,{},execution::IngressOpenMode::RecoverExisting,{},
            admission_check);
        auto sell_source=open_sell(
            execution::IngressOpenMode::RecoverExisting,admission_check);
        assert(buy_source.healthy() && (!sell_source || sell_source->healthy()));
        std::vector<const execution::ExecutionIngressJournal*>
            before_consumption{&buy_source,&external};
        if (sell_source) before_consumption.insert(
            before_consumption.begin()+1,sell_source.get());
        positions::DurablePositionCheckpointV2 early(
            dir/(part==0 ? "early-first.gpc2" : "early-second.gpc2"),
            82+part);
        assert(!crossing_recovery::JointEconomicHandoffV1::capture(
            1,risk,oms,*manifest,registry,before_consumption,early));
      }
      assert(risk::ExternalFillReconcilerV1::apply(risk,oms,external,
          admission->token,6002,30+part,*report)==
          risk::FillReconcileStatusV1::Applied);
      assert(risk::ExternalFillReconcilerV1::apply(risk,oms,external,
          admission->token,6002,30+part,*report)==
          risk::FillReconcileStatusV1::Replay);
      const auto order=oms.snapshot(1,1001);
      assert(order && order->internal==30 && order->external==10*(1-part) &&
             order->executed==40+10*part && order->available()==0);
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
    ems::CrossingRouteOwnerV1 route_owner(route_owner_path,
        ems::CrossingRouteOwnerOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    assert(outbox.healthy() && outbox.state(70)==
           ems::RouteHandoffStateV1::HandoffUnknown && route_owner.healthy() &&
           oms.healthy());
    const auto admission_check=[&](const execution::TradeReportV1& report) {
      if (report.envelope.producer_id==internal_stream.producer_id ||
          report.envelope.producer_id==sell_stream.producer_id)
        return internal_admission(report);
      return outbox.verifies_crossing_report(70,report,external_stream,
          oms,route_owner,risk_path,registry,*manifest,pair_path,
          internal_route_path);
    };
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{}, {},admission_check,
        pair_directory,internal_route_directory,legacy_inventory_path,
        migration_directory);
    assert(oms.healthy() && risk.healthy());
    const auto copied_oms_path=dir/"copied-orders.omj";
    std::filesystem::copy_file(oms_path,copied_oms_path);
    oms::DurableReservationLedger copied_oms(copied_oms_path);
    assert(copied_oms.healthy());
    const execution::TradeReportV1 historical_report{
        {1,1,7,91,1,70,70,1},701,1001,1,10,4001,7,99,
        contracts::Side::Buy,10,100};
    assert(admission_check(historical_report));
    const auto saved_handoff=dir/"restarted-crossing.chh1";
    std::filesystem::rename(handoff_path,saved_handoff);
    std::filesystem::copy_file(saved_handoff,handoff_path);
    assert(!admission_check(historical_report));
    std::filesystem::remove(handoff_path);
    std::filesystem::rename(saved_handoff,handoff_path);
    assert(admission_check(historical_report));
    assert(!outbox.verifies_crossing_report(70,historical_report,
        external_stream,copied_oms,route_owner,risk_path,registry,*manifest,
        pair_path,internal_route_path));
    const auto copied_risk_path=dir/"copied-risk.grk";
    std::filesystem::copy_file(risk_path,copied_risk_path);
    assert(!outbox.verifies_crossing_report(70,historical_report,
        external_stream,oms,route_owner,copied_risk_path,registry,*manifest,
        pair_path,internal_route_path));
    const auto copied_registry_path=dir/"copied-sources.gts";
    std::filesystem::copy_file(registry_path,copied_registry_path);
    execution_flow::DurableIngressSourceRegistry copied_registry(
        copied_registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    assert(copied_registry.healthy());
    assert(!outbox.verifies_crossing_report(70,historical_report,
        external_stream,oms,route_owner,risk_path,copied_registry,*manifest,
        pair_path,internal_route_path));
    const auto copied_manifest_path=dir/"copied-sources.gtm";
    std::filesystem::copy_file(manifest_path,copied_manifest_path);
    const auto copied_manifest=execution_flow::DurableSourceManifestV1::recover(
        copied_manifest_path);
    assert(copied_manifest);
    assert(!outbox.verifies_crossing_report(70,historical_report,
        external_stream,oms,route_owner,risk_path,registry,*copied_manifest,
        pair_path,internal_route_path));
    const auto copied_pair_path=dir/"copied-pair.gtb";
    std::filesystem::copy_file(pair_path,copied_pair_path);
    assert(!outbox.verifies_crossing_report(70,historical_report,
        external_stream,oms,route_owner,risk_path,registry,*manifest,
        copied_pair_path,internal_route_path));
    const auto copied_internal_route_path=dir/"copied-internal-route.gir";
    std::filesystem::copy_file(internal_route_path,copied_internal_route_path);
    assert(!outbox.verifies_crossing_report(70,historical_report,
        external_stream,oms,route_owner,risk_path,registry,*manifest,
        pair_path,copied_internal_route_path));
    {
      execution::ExecutionIngressJournal external(external_path,external_stream,
          {},execution::IngressOpenMode::RecoverExisting,{},admission_check);
      assert(external.healthy() && external.ledger().size()==2);
      const auto positions=positions::PositionDeltaProjectionV1::rebuild(external);
      assert(positions && positions->source_fact_count()==2 &&
             positions->delta_lots(1,10,99)==20);
    }
    const auto all_sources=execution_flow::open_registered_sources(registry,{},
        admission_check);
    assert(all_sources && all_sources->size()==source_count);
    const auto witness=route_owner.capture(1,6002);
    assert(witness);
    const auto replay_claim=outbox.claim_crossing(70,risk,oms,*manifest,registry,
        *all_sources,route_owner,*witness,pair_path,internal_route_path);
    assert(replay_claim.status==ems::OutboxClaimStatusV1::Unknown &&
           !replay_claim.plan);
    const auto pending=risk.discover_unreconciled(oms,*all_sources);
    assert(pending && pending->empty() && risk.oms_consistent(oms));
    assert(oms.reserve_external(6,1,1001,1,6001,21)==
           oms::Status::NoCapacity);
    assert(oms.reserve_crossing_external(7,1,1001,1,6002,20,
        oms::ExternalRouteKindV1::Gro1,70)==
           oms::Status::Replay);
    assert(oms.request_cancel_external(40,1,6002)==oms::Status::Replay);
    const auto order=oms.snapshot(1,1001);
    assert(order && order->internal==30 && order->external==0 &&
           order->executed==50 && order->available()==0);
    std::vector<std::reference_wrapper<
        const execution::ExecutionIngressJournal>> source_views;
    for (const auto& source:*all_sources) source_views.emplace_back(*source);
    const auto all_positions=positions::PositionDeltaProjectionV1::rebuild(
        source_views);
    assert(all_positions && all_positions->source_fact_count()==4 &&
           all_positions->delta_lots(1,10,99)==50 &&
           all_positions->delta_lots(1,20,99)==-30);
    const auto source_ptrs=source_pointers(*all_sources);
    const std::vector<crossing_recovery::CrossingRoutePublicationV1>
        route_evidence{{1,6002,70,&outbox,&route_owner,pair_path,
                        internal_route_path}};
    positions::DurablePositionCheckpointV2 missing_route(
        dir/"missing-route-position.gpc2",84);
    assert(!crossing_recovery::JointEconomicHandoffV1::capture(
        1,risk,oms,*manifest,registry,source_ptrs,missing_route));
    auto wrong_route=route_evidence;
    wrong_route[0].plan_id=71;
    assert(!crossing_recovery::JointEconomicHandoffV1::read(
        risk,oms,*manifest,registry,source_ptrs,missing_route,wrong_route));
    auto duplicate_route=route_evidence;
    duplicate_route.push_back(route_evidence[0]);
    assert(!crossing_recovery::JointEconomicHandoffV1::read(
        risk,oms,*manifest,registry,source_ptrs,missing_route,
        duplicate_route));
    const auto route_file=execution_flow::internal_pair_route_path(
        internal_route_directory,1,9001);
    const auto revoked_file=dir/"revoked-during-position.gir";
    bool revoked_during_sync=false;
    positions::DurablePositionCheckpointV2 raced(dir/"raced-position.gpc2",
        83,positions::PositionCheckpointOpenModeV2::CreateIfMissing,
        [&](int descriptor) {
          if (!revoked_during_sync) {
            std::filesystem::rename(route_file,revoked_file);
            std::filesystem::copy_file(revoked_file,route_file);
            revoked_during_sync=true;
          }
          return ::fsync(descriptor);
        });
    assert(raced.healthy());
    assert(!crossing_recovery::JointEconomicHandoffV1::capture(
        1,risk,oms,*manifest,registry,source_ptrs,raced,route_evidence));
    assert(revoked_during_sync);
    std::filesystem::remove(route_file);
    std::filesystem::rename(revoked_file,route_file);
    assert(risk.oms_consistent(oms));
    const auto restored_pending=risk.discover_unreconciled(oms,*all_sources);
    assert(restored_pending && restored_pending->empty());
    assert(!crossing_recovery::JointEconomicHandoffV1::read(
        risk,oms,*manifest,registry,source_ptrs,raced,route_evidence));
    positions::DurablePositionCheckpointV2 checkpoint(dir/"position.gpc2",81);
    assert(checkpoint.healthy());
    const auto handoff=crossing_recovery::JointEconomicHandoffV1::capture(
        1,risk,oms,*manifest,registry,source_ptrs,checkpoint,route_evidence);
    assert(handoff && handoff->settlement.lines().size()==4);
    const auto saved_publication_handoff=dir/"saved-publication.chh1";
    std::filesystem::rename(handoff_path,saved_publication_handoff);
    std::filesystem::copy_file(saved_publication_handoff,handoff_path);
    assert(!crossing_recovery::JointEconomicHandoffV1::read(
        risk,oms,*manifest,registry,source_ptrs,checkpoint,route_evidence));
    std::filesystem::remove(handoff_path);
    std::filesystem::rename(saved_publication_handoff,handoff_path);
    assert(crossing_recovery::JointEconomicHandoffV1::read(
        risk,oms,*manifest,registry,source_ptrs,checkpoint,route_evidence));
    const auto replay=crossing_recovery::JointEconomicHandoffV1::read(
        risk,oms,*manifest,registry,source_ptrs,checkpoint,route_evidence);
    assert(replay && replay->settlement.lines().size()==4 &&
           replay->risk_cut==handoff->risk_cut &&
           replay->oms_cut==handoff->oms_cut);
    const auto saved=dir/"saved-after-checkpoint.gir";
    std::filesystem::rename(route_file,saved);
    std::filesystem::copy_file(saved,route_file);
    assert(!crossing_recovery::JointEconomicHandoffV1::read(
        risk,oms,*manifest,registry,source_ptrs,checkpoint,route_evidence));
    std::filesystem::remove(route_file);
    std::filesystem::rename(saved,route_file);
    assert(crossing_recovery::JointEconomicHandoffV1::read(
        risk,oms,*manifest,registry,source_ptrs,checkpoint,route_evidence));
  }
  std::filesystem::remove_all(dir);
}

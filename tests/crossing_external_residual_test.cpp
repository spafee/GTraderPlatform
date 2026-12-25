#include <gtrader/legacy_archive/oms_archive_v1.hpp>
#include <gtrader/crossing/crossing.hpp>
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
  const bool migrated=shared_source || scenario=="migrated";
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
    const auto admission_check=[&](const execution::TradeReportV1& report) {
      if (report.envelope.producer_id==internal_stream.producer_id ||
          report.envelope.producer_id==sell_stream.producer_id)
        return internal_admission(report);
      return false; // No legacy external execution proof is accepted.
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
    for (auto kind:oms::OmsArchiveV1::kinds) {
      assert(oms::OmsArchiveV1::reserve_crossing_external(oms,7,1,1001,1,6002,20,kind,70)==oms::Status::Invalid);
      assert(!oms::OmsArchiveV1::external_route_choice(oms,1,6002) && !oms.snapshot_hold(1,6002));
    }
    const auto before=oms.snapshot(1,1001);
    assert(before && before->internal==30 && before->external==0 &&
           before->executed==30 && before->available()==20);
  }
  std::filesystem::remove_all(dir);
}

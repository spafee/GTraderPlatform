#include <gtrader/crossing/crossing.hpp>
#include <gtrader/crossing_recovery/joint_economic_handoff_v1.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/execution_flow/confirmed_pair.hpp>
#include <gtrader/execution_flow/durable_pair_recovery.hpp>
#include <gtrader/execution_flow/internal_pair_route_v1.hpp>
#include <gtrader/execution_flow/legacy_pair_migration_v1.hpp>
#include <gtrader/ems/durable_internal_pair_route_owner_v1.hpp>
#include <gtrader/execution_flow/source_registry.hpp>
#include <gtrader/oms/reservation_ledger.hpp>

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace gtrader;

namespace {

std::string wal_bytes(const std::filesystem::path& path) {
  std::ifstream input(path,std::ios::binary);
  assert(input);
  return {std::istreambuf_iterator<char>(input),{}};
}

void write_v9_report(const std::filesystem::path& path,
    execution::IngressStreamV1 stream,const execution::TradeReportV1& fill,
    const execution::IngressReconciliationVerifierV1& verify) {
  using namespace execution;
  {
    ExecutionIngressJournal journal(path,stream,{},
        IngressOpenMode::CreateIfMissing,{},[](const TradeReportV1&) {
          return false;
        });
    assert(journal.commit_raw_trade(fill).status==IngressAppendStatus::RawDurable);
  }
  ExecutionIngressJournal pending(path,stream,{},
      IngressOpenMode::RecoverExisting,{},{},verify);
  const auto cut=pending.validated_unclassified_raw_cut();
  assert(cut);
  assert(pending.reconcile_unclassified_raw({1,*cut,{1}}).status==
         IngressAppendStatus::ReconciliationCommitted);
}

void test_confirmed_external_rechecks_v8_authority() {
  using namespace execution;
  char pattern[]="/tmp/gtrader-oms-v8-revoked-XXXXXX";
  assert(::mkdtemp(pattern));
  const std::filesystem::path dir(pattern);
  const IngressStreamV1 stream{1,90,7,42};
  const TradeReportV1 fill{{1,1,7,90,1,800,700,1},900,2001,1,10,
      4001,7,99,contracts::Side::Buy,10,100};
  bool authorized=true;
  const auto admit=[&](const TradeReportV1& report) {
    return authorized && report.execution_id==fill.execution_id;
  };
  {
    ExecutionIngressJournal writer(dir/"ingress.gtw",stream,{},
        IngressOpenMode::CreateIfMissing,{},admit);
    assert(writer.enable_strict_trade_admission());
    assert(writer.commit_raw_trade(fill).status==IngressAppendStatus::RawDurable);
    assert(writer.classify_raw_trade().ack==AckLevel::BusinessApplied);
  }
  ExecutionIngressJournal ingress(dir/"ingress.gtw",stream,{},
      IngressOpenMode::RecoverExisting,{},admit);
  assert(ingress.healthy() && ingress.ledger().size()==1);
  oms::DurableReservationLedger orders(dir/"orders.oms");
  assert(orders.add({1,2001,1,10,7,99,80,contracts::Side::Buy})==oms::Status::Ok);
  assert(orders.reserve_external(70,1,2001,1,7001,60)==oms::Status::Ok);
  const auto reserved=wal_bytes(dir/"orders.oms");
  authorized=false;
  assert(execution_flow::apply_confirmed_external(orders,ingress,
      {1,2001,1,7001},runtime::identity_of(fill.envelope),72)==
      execution_flow::FlowStatus::NotCommitted);
  assert(wal_bytes(dir/"orders.oms")==reserved);
  std::filesystem::remove_all(dir);
}

void test_confirmed_pair_rechecks_v8_authority() {
  using namespace execution;
  char pattern[]="/tmp/gtrader-pair-v8-revoked-XXXXXX";
  assert(::mkdtemp(pattern));
  const std::filesystem::path dir(pattern);
  const IngressStreamV1 stream{1,90,7,42};
  const contracts::ExecutionIntentV1 buy{101,1,10,501,7,99,
      contracts::Side::Buy,110,80,3101};
  const contracts::ExecutionIntentV1 sell{102,1,20,502,7,99,
      contracts::Side::Sell,90,60,3102};
  const auto proposal=crossing::propose(buy,sell,{5,{{1,10,20,7,99}}},
      {7,99,100,11,5},{90,1,99,45,1,5,6,1});
  assert(proposal.proposal);
  const execution_flow::AdmittedPairV1 admitted{
      *proposal.proposal,1001,1,1002,1,5001,5002};
  const TradeReportV1 buy_fill{{1,1,7,90,1,800,700,1},501,1001,1,10,
      4001,7,99,contracts::Side::Buy,30,100};
  const TradeReportV1 sell_fill{{2,1,7,90,2,800,700,1},502,1002,1,20,
      4001,7,99,contracts::Side::Sell,30,100};
  bool authorized=true;
  const auto admit=[&](const TradeReportV1&) { return authorized; };
  {
    ExecutionIngressJournal writer(dir/"ingress.gtw",stream,{},
        IngressOpenMode::CreateIfMissing,{},admit);
    assert(writer.enable_strict_trade_admission());
    for (const auto& fill:{buy_fill,sell_fill}) {
      assert(writer.commit_raw_trade(fill).status==IngressAppendStatus::RawDurable);
      assert(writer.classify_raw_trade().ack==AckLevel::BusinessApplied);
    }
  }
  ExecutionIngressJournal ingress(dir/"ingress.gtw",stream,{},
      IngressOpenMode::RecoverExisting,{},admit);
  assert(ingress.healthy() && ingress.ledger().size()==2);
  oms::DurableReservationLedger orders(dir/"orders.oms");
  assert(orders.add({1,1001,1,10,7,99,80,contracts::Side::Buy})==oms::Status::Ok);
  assert(orders.add({1,1002,1,20,7,99,60,contracts::Side::Sell})==oms::Status::Ok);
  assert(orders.reserve_pair(1,1,1001,1,1002,1,5001,5002,60)==oms::Status::Ok);
  const auto reserved=wal_bytes(dir/"orders.oms");
  authorized=false;
  assert(execution_flow::apply_confirmed_pair(orders,ingress,admitted,
      runtime::identity_of(buy_fill.envelope),
      runtime::identity_of(sell_fill.envelope),2)==
      execution_flow::FlowStatus::NotCommitted);
  assert(wal_bytes(dir/"orders.oms")==reserved);
  std::filesystem::remove_all(dir);
}

void test_new_pair_binding_requires_durable_route_proof() {
  using namespace execution;
  using namespace execution_flow;
  for (const int scenario : {0,1,2,3,4,5,6}) {
  const bool route_before_facts=scenario!=0;
  char pattern[]="/tmp/gtrader-pair-route-proof-XXXXXX";
  assert(::mkdtemp(pattern));
  const std::filesystem::path dir(pattern);
  const IngressStreamV1 buy_stream{1,90,7,42};
  const IngressStreamV1 sell_stream{1,91,7,43};
  const contracts::ExecutionIntentV1 buy{101,1,10,501,7,99,
      contracts::Side::Buy,110,80,3101};
  const contracts::ExecutionIntentV1 sell{102,1,20,502,7,99,
      contracts::Side::Sell,90,60,3102};
  const auto proposal=crossing::propose(buy,sell,{5,{{1,10,20,7,99}}},
      {7,99,100,11,5},{90,1,99,45,1,5,6,1});
  assert(proposal.proposal);
  const AdmittedPairV1 admitted{*proposal.proposal,1001,1,1002,1,5001,5002};
  const TradeReportV1 buy_fill{{1,1,7,90,1,800,9001,1},501,1001,1,10,
      4001,7,99,contracts::Side::Buy,30,100};
  const TradeReportV1 sell_fill{{2,1,7,91,1,800,9001,1},502,1002,1,20,
      4001,7,99,contracts::Side::Sell,30,100};
  const auto admit=[](const TradeReportV1& report) {
    return report.envelope.causation_id==9001;
  };
  const std::function<bool(const TradeReportV1&)> policy=
      scenario==5 ? std::function<bool(const TradeReportV1&)>{} :
      scenario==6 ? std::function<bool(const TradeReportV1&)>{
          [](const TradeReportV1&) { return true; }} : admit;
  ExecutionIngressJournal buy_ingress(dir/"buy.gtw",buy_stream,{},
      IngressOpenMode::CreateIfMissing,{},policy);
  ExecutionIngressJournal sell_ingress(dir/"sell.gtw",sell_stream,{},
      IngressOpenMode::CreateIfMissing,{},policy);
  if (scenario!=5) {
    assert(buy_ingress.enable_strict_trade_admission());
    assert(sell_ingress.enable_strict_trade_admission());
  }
  DurableIngressSourceRegistry registry(dir/"sources.gts");
  assert(registry.register_source(buy_ingress));
  assert(registry.register_source(sell_ingress));
  const auto cut=registry.capture_cut();
  assert(cut);
  oms::DurableReservationLedger orders(dir/"orders.oms");
  assert(orders.add({1,1001,1,10,7,99,80,contracts::Side::Buy})==oms::Status::Ok);
  assert(orders.add({1,1002,1,20,7,99,60,contracts::Side::Sell})==oms::Status::Ok);
  assert(orders.reserve_pair(1,1,1001,1,1002,1,5001,5002,60)==oms::Status::Ok);
  PairBindingV3 binding{{{admitted,runtime::identity_of(buy_fill.envelope),
      runtime::identity_of(sell_fill.envelope),2},buy_stream.epoch,
      sell_stream.epoch},9001,cut->device,cut->inode,cut->byte_size,
      cut->prefix_crc32,cut->sources.size(),1,1,1,1};
  auto route=std::make_unique<ems::DurableInternalPairRouteOwnerV1>(dir/"route.gir",
      InternalPairRouteOpenModeV1::CreateIfMissing,
      [scenario](int descriptor) {
        if (scenario==2) { errno=EIO; return -1; }
        return ::fsync(descriptor);
      });
  assert(route->healthy());
  if (scenario==4) {
    const auto before_raw=wal_bytes(dir/"orders.oms");
    assert(buy_ingress.commit_raw_trade(buy_fill).status==
        IngressAppendStatus::RawDurable);
    assert(buy_ingress.unclassified_raw_report());
    assert(!route->accept(binding,orders,registry,buy_ingress,sell_ingress));
    assert(wal_bytes(dir/"orders.oms")==before_raw);
    std::filesystem::remove_all(dir);
    continue;
  }
  if (route_before_facts) {
    const bool accepted=route->accept(binding,orders,registry,buy_ingress,sell_ingress);
    assert(accepted==(scenario!=2));
    if (scenario==1) {
      auto changed=binding;
      ++changed.route_decision_id;
      assert(!route->accept(changed,orders,registry,buy_ingress,sell_ingress));
      const auto child=::fork();
      assert(child>=0);
      if (child==0) {
        assert(!route->healthy());
        assert(!route->accept(binding,orders,registry,buy_ingress,sell_ingress));
        ::_exit(0);
      }
      int status{};
      assert(::waitpid(child,&status,0)==child && WIFEXITED(status) &&
          WEXITSTATUS(status)==0);
    }
    if (scenario==2) {
      assert(route->status()==InternalPairRouteStatusV1::IoError);
      route.reset();
      route=std::make_unique<ems::DurableInternalPairRouteOwnerV1>(dir/"route.gir",
          InternalPairRouteOpenModeV1::RecoverExisting);
      assert(route->healthy());
    }
    const auto route_cut=route->capture_cut();
    assert(route_cut);
    binding.route_file_device=route_cut->device;
    binding.route_file_inode=route_cut->inode;
    binding.route_file_bytes=route_cut->byte_size;
    binding.route_file_crc32=route_cut->prefix_crc32;
  }
  auto recovery=std::make_unique<DurablePairRecovery>(dir/"pair.gtb",binding);
  assert(recovery->healthy() && !recovery->checkpointed());
  if (scenario==5) {
    assert(buy_ingress.append(buy_fill).ack==AckLevel::BusinessApplied);
    assert(sell_ingress.append(sell_fill).ack==AckLevel::BusinessApplied);
  } else {
    auto received_buy=buy_fill;
    if (scenario==6) received_buy.envelope.causation_id=9002;
    assert(buy_ingress.commit_raw_trade(received_buy).status==
        IngressAppendStatus::RawDurable);
    assert(buy_ingress.classify_raw_trade().ack==AckLevel::BusinessApplied);
    assert(sell_ingress.commit_raw_trade(sell_fill).status==IngressAppendStatus::RawDurable);
    assert(sell_ingress.classify_raw_trade().ack==AckLevel::BusinessApplied);
  }
  const auto before=wal_bytes(dir/"orders.oms");
  assert(recovery->reconcile(orders,buy_ingress,sell_ingress)==
      FlowStatus::SourceUnavailable);
  assert(!recovery->checkpointed() && wal_bytes(dir/"orders.oms")==before);
  if (route_before_facts) {
    if (scenario==5) {
      assert(recovery->reconcile(orders,buy_ingress,sell_ingress,registry,
          route->proof())==FlowStatus::SourceUnavailable);
      assert(wal_bytes(dir/"orders.oms")==before);
      std::filesystem::remove_all(dir);
      continue;
    }
    if (scenario==6) {
      assert(recovery->reconcile(orders,buy_ingress,sell_ingress,registry,
          route->proof())==FlowStatus::SourceUnavailable);
      assert(wal_bytes(dir/"orders.oms")==before);
      std::filesystem::remove_all(dir);
      continue;
    }
    if (scenario==3) {
      ExecutionIngressJournal extra(dir/"extra.gtw",{1,92,7,44});
      assert(registry.register_source(extra));
      assert(route->proof().verifies(binding,orders,registry,buy_ingress,
          sell_ingress));
    }
    assert(route->proof().verifies(binding,orders,registry,buy_ingress,sell_ingress));
    auto changed=binding;
    ++changed.route_decision_id;
    assert(!route->proof().verifies(changed,orders,registry,buy_ingress,sell_ingress));
    std::filesystem::rename(dir/"pair.gtb",dir/"pair-old.gtb");
    { std::ofstream replacement(dir/"pair.gtb"); replacement.put('x'); }
    assert(recovery->reconcile(orders,buy_ingress,sell_ingress,registry,
        route->proof())==FlowStatus::SourceUnavailable);
    assert(wal_bytes(dir/"orders.oms")==before);
    std::filesystem::remove(dir/"pair.gtb");
    std::filesystem::rename(dir/"pair-old.gtb",dir/"pair.gtb");
    std::filesystem::rename(dir/"route.gir",dir/"route-old.gir");
    { std::ofstream replacement(dir/"route.gir"); replacement.put('x'); }
    assert(!route->healthy());
    assert(recovery->reconcile(orders,buy_ingress,sell_ingress,registry,route->proof())==
        FlowStatus::SourceUnavailable);
    assert(wal_bytes(dir/"orders.oms")==before);
    std::filesystem::remove(dir/"route.gir");
    std::filesystem::rename(dir/"route-old.gir",dir/"route.gir");
    assert(recovery->reconcile(orders,buy_ingress,sell_ingress,registry,route->proof())==
        FlowStatus::Applied);
    assert(recovery->checkpointed());
    assert(orders.snapshot(1,1001)->executed==30);
    assert(orders.snapshot(1,1002)->executed==30);
    assert(route->accept(binding,orders,registry,buy_ingress,sell_ingress));
    route.reset();
    const auto accepted_bytes=wal_bytes(dir/"route.gir");
    std::filesystem::copy_file(dir/"route.gir",dir/"copied.gir");
    ems::DurableInternalPairRouteOwnerV1 copied(dir/"copied.gir",
        InternalPairRouteOpenModeV1::RecoverExisting);
    assert(copied.healthy());
    assert(!copied.proof().verifies(binding,orders,registry,buy_ingress,sell_ingress));
    {
      std::ofstream torn(dir/"torn.gir",std::ios::binary);
      torn.write(accepted_bytes.data(),3);
    }
    ems::DurableInternalPairRouteOwnerV1 torn(dir/"torn.gir",
        InternalPairRouteOpenModeV1::RecoverExisting);
    assert(torn.healthy() && std::filesystem::file_size(dir/"torn.gir")==0);
    auto corrupt_bytes=accepted_bytes;
    corrupt_bytes[24]^=0x01;
    {
      std::ofstream corrupt(dir/"corrupt.gir",std::ios::binary);
      corrupt.write(corrupt_bytes.data(),
          static_cast<std::streamsize>(corrupt_bytes.size()));
    }
    ems::DurableInternalPairRouteOwnerV1 corrupt(dir/"corrupt.gir",
        InternalPairRouteOpenModeV1::RecoverExisting);
    assert(corrupt.status()==InternalPairRouteStatusV1::Corrupt);
    ems::DurableInternalPairRouteOwnerV1 reopened(dir/"route.gir",
        InternalPairRouteOpenModeV1::RecoverExisting);
    assert(reopened.healthy());
    assert(reopened.proof().verifies(binding,orders,registry,buy_ingress,sell_ingress));
    recovery.reset();
    recovery=std::make_unique<DurablePairRecovery>(dir/"pair.gtb",binding,
        PairOpenMode::RecoverExisting);
    assert(recovery->healthy() && recovery->checkpointed());
    assert(recovery->reconcile(orders,buy_ingress,sell_ingress,registry,reopened.proof())==
        FlowStatus::Replay);
  } else {
    assert(!route->accept(binding,orders,registry,buy_ingress,sell_ingress));
    assert(recovery->reconcile(orders,buy_ingress,sell_ingress,registry,route->proof())==
        FlowStatus::SourceUnavailable);
    assert(wal_bytes(dir/"orders.oms")==before);
  }
  std::filesystem::remove_all(dir);
  }
}

void verify_legacy_migration_staging_entries_fail_closed(
    const std::filesystem::path& migration_dir,
    const std::filesystem::path& record_path,
    const std::filesystem::path& raced_staging,
    const std::function<void()>& inject_staging_symlink,
    const std::function<risk::RiskSourceDiscoveryStatusV1()>& discover) {
  using Discovery=risk::RiskSourceDiscoveryStatusV1;
  const auto abandoned=migration_dir/".lpm-pending-10-2";
  { std::ofstream staged(abandoned); staged << "incomplete"; }
  assert(discover()==Discovery::Ready);

  { std::ofstream staged(raced_staging); staged << "incomplete"; }
  inject_staging_symlink();
  assert(discover()==Discovery::EvidenceUnavailable);
  assert(std::filesystem::is_symlink(raced_staging));
  std::filesystem::remove(raced_staging);
  assert(discover()==Discovery::Ready);
  std::filesystem::remove(abandoned);

  const auto staged_link=migration_dir/".lpm-pending-10-3";
  std::filesystem::create_symlink(record_path,staged_link);
  assert(discover()==Discovery::EvidenceUnavailable);
  std::filesystem::remove(staged_link);
  assert(discover()==Discovery::Ready);

  const auto staged_fifo=migration_dir/".lpm-pending-10-4";
  assert(::mkfifo(staged_fifo.c_str(),0600)==0);
  assert(discover()==Discovery::EvidenceUnavailable);
  assert(std::filesystem::remove(staged_fifo));
  assert(discover()==Discovery::Ready);
}

void test_legacy_pair_requires_independent_route_after_restart() {
  using namespace execution;
  using namespace execution_flow;
  for (const bool single_source : {true,false}) {
    char pattern[]="/tmp/gtrader-legacy-pair-proof-XXXXXX";
    assert(::mkdtemp(pattern));
    const std::filesystem::path dir(pattern);
    const auto pairs=dir/"pairs",routes=dir/"routes";
    assert(std::filesystem::create_directory(pairs));
    assert(std::filesystem::create_directory(routes));
    const auto gtb=pair_binding_path(pairs,1,2);
    const auto gir=internal_pair_route_path(routes,1,9001);
    const auto manifest_path=dir/"sources.gtm";
    const auto omj=dir/"orders.oms";
    const auto bp=dir/"buy.gtw",sp=dir/"sell.gtw";
    const IngressStreamV1 buy_stream{1,90,7,42};
    const IngressStreamV1 sell_stream=single_source ? buy_stream :
        IngressStreamV1{1,91,7,43};
    const contracts::ExecutionIntentV1 buy{101,1,10,501,7,99,
        contracts::Side::Buy,110,80,3101};
    const contracts::ExecutionIntentV1 sell{102,1,20,502,7,99,
        contracts::Side::Sell,90,60,3102};
    const auto proposal=crossing::propose(buy,sell,{5,{{1,10,20,7,99}}},
        {7,99,100,11,5},{90,1,99,45,1,5,6,1});
    assert(proposal.proposal);
    const AdmittedPairV1 admitted{*proposal.proposal,1001,1,1002,1,5001,5002};
    const TradeReportV1 buy_fill{{1,1,7,90,1,800,9001,1},501,1001,1,10,
        4001,7,99,contracts::Side::Buy,30,100};
    const TradeReportV1 sell_fill{{2,1,7,sell_stream.producer_id,
        single_source ? 2U : 1U,800,9001,1},502,1002,1,20,
        4001,7,99,contracts::Side::Sell,30,100};
    std::function<void()> admit_hook;
    const auto admit=[&](const TradeReportV1& report) {
      if (admit_hook) admit_hook();
      return report.envelope.causation_id==9001;
    };
    const auto open_source=[&](const auto& path,const auto& stream,auto mode) {
      auto ingress=std::make_unique<ExecutionIngressJournal>(
          path,stream,std::function<int(int)>{},mode,
          std::optional<IngressFileIdentityV1>{},admit);
      if (mode==IngressOpenMode::CreateIfMissing)
        assert(ingress->enable_strict_trade_admission());
      assert(ingress->healthy() && ingress->strict_trade_admission_enabled());
      return ingress;
    };
    PairBindingV3 evidence{{{admitted,runtime::identity_of(buy_fill.envelope),
        runtime::identity_of(sell_fill.envelope),2},buy_stream.epoch,
        sell_stream.epoch},9001};
    const auto seed_orders=[](oms::DurableReservationLedger& orders) {
      assert(orders.add({1,1001,1,10,7,99,80,contracts::Side::Buy})==oms::Status::Ok);
      assert(orders.add({1,1002,1,20,7,99,60,contracts::Side::Sell})==oms::Status::Ok);
      assert(orders.reserve_pair(1,1,1001,1,1002,1,5001,5002,60)==oms::Status::Ok);
    };
    {
      auto buy_wal=open_source(bp,buy_stream,IngressOpenMode::CreateIfMissing);
      auto sell_wal=single_source ? nullptr :
          open_source(sp,sell_stream,IngressOpenMode::CreateIfMissing);
      auto& sell_ingress=sell_wal ? *sell_wal : *buy_wal;
      DurableIngressSourceRegistry registry(dir/"sources.gts");
      assert(registry.register_source(*buy_wal));
      if (sell_wal) assert(registry.register_source(*sell_wal));
      const auto streams=single_source ? std::vector{buy_stream} :
          std::vector{buy_stream,sell_stream};
      assert(DurableSourceManifestV1::publish(manifest_path,1,registry,streams));
      const auto source_cut=registry.capture_cut();
      assert(source_cut);
      evidence.source_registry_device=source_cut->device;
      evidence.source_registry_inode=source_cut->inode;
      evidence.source_registry_bytes=source_cut->byte_size;
      evidence.source_registry_crc32=source_cut->prefix_crc32;
      evidence.source_registry_count=source_cut->sources.size();
      oms::DurableReservationLedger orders(omj);
      seed_orders(orders);
      ems::DurableInternalPairRouteOwnerV1 route(gir);
      assert(route.accept(evidence,orders,registry,*buy_wal,sell_ingress));
      const auto route_cut=route.capture_cut();
      assert(route_cut);
      evidence.route_file_device=route_cut->device;
      evidence.route_file_inode=route_cut->inode;
      evidence.route_file_bytes=route_cut->byte_size;
      evidence.route_file_crc32=route_cut->prefix_crc32;
      assert(buy_wal->commit_raw_trade(buy_fill).status==IngressAppendStatus::RawDurable);
      assert(buy_wal->classify_raw_trade().ack==AckLevel::BusinessApplied);
      assert(sell_ingress.commit_raw_trade(sell_fill).status==IngressAppendStatus::RawDurable);
      assert(sell_ingress.classify_raw_trade().ack==AckLevel::BusinessApplied);
      auto legacy=single_source
          ? std::make_unique<DurablePairRecovery>(gtb,evidence.scoped.pair)
          : std::make_unique<DurablePairRecovery>(gtb,evidence.scoped);
      assert(!legacy->verifies_legacy_checkpoint(
          evidence,orders,*buy_wal,sell_ingress,registry,route.proof()));
      const auto status=single_source ? legacy->reconcile(orders,*buy_wal) :
          legacy->reconcile(orders,*buy_wal,sell_ingress);
      assert(status==FlowStatus::Applied && legacy->checkpointed());
    }

    const auto old_pair=wal_bytes(gtb),old_oms=wal_bytes(omj);
    const auto inventory_path=dir/"quarantine.lpq";
    const auto migration_dir=dir/"migrations";
    assert(std::filesystem::create_directory(migration_dir));
    {
      LegacyPairQuarantineV1 inventory(inventory_path);
      assert(inventory.quarantine(gtb)==LegacyPairQuarantineStatusV1::Appended);
    }
    DurableIngressSourceRegistry registry(dir/"sources.gts",
        SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=DurableSourceManifestV1::recover(manifest_path);
    assert(manifest);
    const auto raced_staging=migration_dir/".lpm-pending-10-5";
    const auto replacement_link=migration_dir/"replacement-link";
    bool inject_staging_symlink=false,staging_symlink_injected=false;
    risk::RiskMigrationScanHooksV1 migration_scan_hooks;
    migration_scan_hooks.after_staging_entry_list=[&](const auto& directory) {
      if (!inject_staging_symlink || staging_symlink_injected ||
          directory!=migration_dir) return;
      std::filesystem::create_symlink(migration_dir/"pair-1-2.lpm",
                                      replacement_link);
      std::filesystem::rename(replacement_link,raced_staging);
      staging_symlink_injected=true;
    };
    risk::DurableQuantityRiskLedgerV1 risk_ledger(dir/"risk.grk",*manifest,registry,
        risk::RiskJournalOpenModeV1::CreateIfMissing,{},{},admit,
        pairs,routes,inventory_path,migration_dir,std::move(migration_scan_hooks));
    assert(risk_ledger.healthy());
    auto buy_wal=open_source(bp,buy_stream,IngressOpenMode::RecoverExisting);
    auto sell_wal=single_source ? nullptr :
        open_source(sp,sell_stream,IngressOpenMode::RecoverExisting);
    const auto& sell_ingress=sell_wal ? *sell_wal : *buy_wal;
    oms::DurableReservationLedger orders(omj);
    DurablePairRecovery pair(gtb,std::nullopt,PairOpenMode::InspectExistingReadOnly);
    auto route=std::make_unique<ems::DurableInternalPairRouteOwnerV1>(
        gir,InternalPairRouteOpenModeV1::RecoverExisting);
    assert(pair.version()==(single_source ? 1 : 2));
    const auto verifies=[&](const PairBindingV3& proof,const auto& owner) -> bool {
      return pair.verifies_legacy_checkpoint(
          proof,orders,*buy_wal,sell_ingress,registry,owner.proof());
    };
    assert(verifies(evidence,*route));
    assert(verifies(evidence,*route));
    auto mismatched=evidence;
    ++mismatched.scoped.pair.admitted.proposal.policy_version;
    assert(!verifies(mismatched,*route));
    mismatched=evidence;
    ++mismatched.scoped.sell_epoch;
    assert(!verifies(mismatched,*route));
    ems::DurableInternalPairRouteOwnerV1 absent(dir/"missing.gir",
        InternalPairRouteOpenModeV1::RecoverExisting);
    assert(!verifies(evidence,absent));
    std::filesystem::copy_file(gir,dir/"copied.gir");
    ems::DurableInternalPairRouteOwnerV1 copied(dir/"copied.gir",
        InternalPairRouteOpenModeV1::RecoverExisting);
    assert(!verifies(evidence,copied));
    const auto reject_changed_journal=[&](const auto& path,const auto& bytes) {
      const int descriptor=::open(path.c_str(),O_RDWR|O_CLOEXEC);
      assert(descriptor>=0);
      const auto offset=static_cast<off_t>(bytes.size()-1);
      const auto changed=static_cast<unsigned char>(bytes.back()^1);
      assert(::pwrite(descriptor,&changed,1,offset)==1);
      const bool matches=verifies(evidence,*route);
      assert(::pwrite(descriptor,&bytes.back(),1,offset)==1 && ::close(descriptor)==0);
      return !matches;
    };
    assert(reject_changed_journal(gtb,old_pair));
    assert(reject_changed_journal(omj,old_oms));
    const auto displaced=dir/"held.oms";
    std::filesystem::rename(omj,displaced);
    std::filesystem::copy_file(displaced,omj);
    assert(!verifies(evidence,*route));
    std::filesystem::remove(omj);
    std::filesystem::rename(displaced,omj);
    assert(verifies(evidence,*route));
    assert(wal_bytes(gtb)==old_pair && wal_bytes(omj)==old_oms);
    assert(orders.snapshot(1,1001)->executed==30 &&
           orders.snapshot(1,1002)->executed==30);

    const auto different_omj=dir/"different.oms";
    oms::DurableReservationLedger different(different_omj);
    seed_orders(different);
    const auto original_command=evidence.scoped.pair.command_id;
    assert(different.apply_pair_fill(3,1,5001,5002,
        buy_fill.execution_id,sell_fill.execution_id,30)==oms::Status::Ok);
    const auto verify_different=[&] {
      return pair.verifies_legacy_checkpoint(
          evidence,different,*buy_wal,sell_ingress,registry,route->proof());
    };
    auto different_bytes=wal_bytes(different_omj);
    assert(!verify_different() && wal_bytes(different_omj)==different_bytes);
    assert(different.reserve_external(original_command,1,1001,1,6001,200)==
           oms::Status::NoCapacity);
    assert(different.command_id_used(1,original_command)==std::optional(true));
    different_bytes=wal_bytes(different_omj);
    assert(!verify_different() && wal_bytes(different_omj)==different_bytes);
    assert(different.reserve_external(original_command,1,1001,1,6001,200)==
           oms::Status::NoCapacity);

    const auto initial_inventory=wal_bytes(inventory_path);
    LegacyPairQuarantineReaderV1 inventory(inventory_path);
    std::vector<const ExecutionIngressJournal*> sources{buy_wal.get()};
    if (sell_wal) sources.push_back(sell_wal.get());
    using Discovery=risk::RiskSourceDiscoveryStatusV1;
    assert(risk_ledger.discover_unreconciled_sources(orders,sources).status==
           Discovery::NeedsReconciliation);
    assert(!risk_ledger.discover_unreconciled(orders,sources));
    assert(!risk_ledger.discover_unreconciled_cancels(orders,sources));
    using Migration=LegacyPairMigrationStatusV1;
    const auto publish=[&](const PairBindingV3& proof,const auto& backup,
                           const auto& sources,const auto& sync) {
      return persist_legacy_pair_migration(
          migration_dir,pair,sources,proof,backup,*buy_wal,sell_ingress,registry,
          route->proof(),sync);
    };
    const auto recover=[&] {
      return recover_legacy_pair_migration(migration_dir,1,original_command);
    };
    const auto no_sync_override=std::function<int(int)>{};
    assert(recover().status==Migration::Missing);
    const auto record_path=migration_dir/"pair-1-2.lpm";
    assert(::mkfifo(record_path.c_str(),0600)==0);
    assert(recover().status==Migration::Corrupt);
    assert(std::filesystem::remove(record_path));
    assert(publish(evidence,different,inventory,no_sync_override)==
           Migration::InvalidEvidence);
    assert(publish(mismatched,orders,inventory,no_sync_override)==
           Migration::InvalidEvidence);
    assert(publish(evidence,orders,inventory,[](int) { return -1; })==
           Migration::IoError);
    assert(recover().status==Migration::Missing);
    assert(publish(evidence,orders,inventory,[](int fd) {
      const char corrupt='X';
      assert(::pwrite(fd,&corrupt,1,0)==1);
      return ::fsync(fd);
    })==Migration::IoError);
    assert(recover().status==Migration::Missing);
    unsigned sync_attempts{};
    assert(publish(evidence,orders,inventory,[&](int fd) {
      return ++sync_attempts==2 ? -1 : ::fsync(fd);
    })==Migration::IoError);
    const auto recovered=recover();
    assert(recovered.status==Migration::Replay && recovered.record);
    assert(verifies_legacy_pair_migration(*recovered.record,pair,inventory,
        orders,*buy_wal,sell_ingress,registry,route->proof()));
    assert(!verifies_legacy_pair_migration(*recovered.record,pair,inventory,
        different,*buy_wal,sell_ingress,registry,route->proof()));
    assert(publish(evidence,orders,inventory,no_sync_override)==Migration::Replay);
    const auto other_inventory_path=dir/"quarantine-copy.lpq";
    assert(std::filesystem::copy_file(inventory_path,other_inventory_path));
    LegacyPairQuarantineReaderV1 other_inventory(other_inventory_path);
    assert(other_inventory.healthy());
    assert(publish(evidence,orders,other_inventory,no_sync_override)==Migration::Conflict);
    assert(!verifies_legacy_pair_migration(*recovered.record,pair,other_inventory,
        orders,*buy_wal,sell_ingress,registry,route->proof()));
    const auto original_record=wal_bytes(record_path);
    const int lpm=::open(record_path.c_str(),O_RDWR|O_CLOEXEC);
    assert(lpm>=0);
    const char corrupt='X';
    assert(::pwrite(lpm,&corrupt,1,0)==1);
    assert(recover().status==Migration::Corrupt);
    assert(::pwrite(lpm,&original_record.front(),1,0)==1 && ::close(lpm)==0);
    assert(recover().status==Migration::Replay);
    const auto normal_dir=dir/"normal-migrations";
    assert(std::filesystem::create_directory(normal_dir));
    assert(persist_legacy_pair_migration(normal_dir,pair,inventory,evidence,
        orders,*buy_wal,sell_ingress,registry,route->proof())==Migration::Published);

    std::size_t admissions{};
    admit_hook=[&] { ++admissions; };
    assert(verifies_legacy_pair_migration(*recovered.record,pair,inventory,
        orders,*buy_wal,sell_ingress,registry,route->proof()));
    const auto first_pass=admissions;
    assert(first_pass>0);
    admissions=0;
    const auto hidden=dir/"hidden.lpm";
    admit_hook=[&] {
      if (++admissions==first_pass+1)
        std::filesystem::rename(record_path,hidden);
    };
    assert(publish(evidence,orders,inventory,no_sync_override)==Migration::IoError);
    admit_hook={};
    std::filesystem::rename(hidden,record_path);
    assert(recover().status==Migration::Replay);
    route.reset();
    const auto ready=risk_ledger.discover_unreconciled_sources(orders,sources);
    assert(ready.status==Discovery::Ready && ready.pending_fills.empty() &&
           ready.pending_cancels.empty() && ready.legacy_blockers.empty());
    positions::DurablePositionCheckpointV2 checkpoint(dir/"position.gpc2",71);
    const auto joint=crossing_recovery::JointEconomicHandoffV1::capture(
        1,risk_ledger,orders,*manifest,registry,sources,checkpoint);
    assert(joint && joint->migration_cut && joint->settlement.lines().size()==2);
    for (const auto& line:joint->settlement.lines())
      assert(line.effective_lots==30 && line.effective_price_ticks==100 &&
             !line.correction);
    const auto& position=joint->settlement.position_snapshot();
    assert(position.position_lots(1,10,99)==30 &&
           position.position_lots(1,20,99)==-30);
    verify_legacy_migration_staging_entries_fail_closed(
        migration_dir,record_path,raced_staging,
        [&] { inject_staging_symlink=true; },
        [&] { return risk_ledger.discover_unreconciled_sources(orders,sources).status; });
    inject_staging_symlink=false;
    assert(staging_symlink_injected);
    std::filesystem::copy_file(record_path,migration_dir/"pair-1-3.lpm");
    assert(risk_ledger.discover_unreconciled_sources(orders,sources).status==
           Discovery::EvidenceUnavailable);
    assert(!risk_ledger.discover_unreconciled_cancels(orders,sources));
    std::filesystem::remove(migration_dir/"pair-1-3.lpm");
    std::filesystem::rename(record_path,hidden);
    assert(risk_ledger.discover_unreconciled_sources(orders,sources).status==
           Discovery::NeedsReconciliation);
    assert(!crossing_recovery::JointEconomicHandoffV1::read(
        risk_ledger,orders,*manifest,registry,sources,checkpoint));
    std::filesystem::rename(hidden,record_path);
    const auto replay=crossing_recovery::JointEconomicHandoffV1::read(
        risk_ledger,orders,*manifest,registry,sources,checkpoint);
    assert(replay && replay->settlement.lines().size()==2 &&
           replay->source_cuts==joint->source_cuts &&
           replay->migration_cut && replay->migration_cut!=joint->migration_cut);
    bool moved_before_publication=false;
    positions::DurablePositionCheckpointV2 raced(dir/"raced.gpc2",72,
        positions::PositionCheckpointOpenModeV2::CreateIfMissing,
        [&](int fd) {
          if (!moved_before_publication) {
            std::filesystem::rename(record_path,hidden);
            moved_before_publication=true;
          }
          return ::fsync(fd);
        });
    assert(!crossing_recovery::JointEconomicHandoffV1::capture(
        1,risk_ledger,orders,*manifest,registry,sources,raced));
    assert(moved_before_publication);
    std::filesystem::rename(hidden,record_path);
    bool copied_before_publication=false;
    positions::DurablePositionCheckpointV2 copied_evidence(dir/"copied-evidence.gpc2",73,
        positions::PositionCheckpointOpenModeV2::CreateIfMissing,
        [&](int fd) {
          if (!copied_before_publication) {
            std::filesystem::rename(record_path,hidden);
            std::filesystem::copy_file(hidden,record_path);
            copied_before_publication=true;
          }
          return ::fsync(fd);
        });
    assert(!crossing_recovery::JointEconomicHandoffV1::capture(
        1,risk_ledger,orders,*manifest,registry,sources,copied_evidence));
    assert(copied_before_publication);
    std::filesystem::remove(record_path);
    std::filesystem::rename(hidden,record_path);
    admissions=0;
    admit_hook=[&] { ++admissions; };
    assert(crossing_recovery::JointEconomicHandoffV1::read(
        risk_ledger,orders,*manifest,registry,sources,checkpoint));
    const auto final_admission=admissions;
    assert(final_admission>0);
    admissions=0;
    admit_hook=[&] {
      if (++admissions==final_admission)
        std::filesystem::rename(record_path,hidden);
    };
    assert(!crossing_recovery::JointEconomicHandoffV1::read(
        risk_ledger,orders,*manifest,registry,sources,checkpoint));
    admit_hook={};
    assert(admissions==final_admission);
    std::filesystem::rename(hidden,record_path);
    const int oms_fd=::open(omj.c_str(),O_RDWR|O_CLOEXEC);
    assert(oms_fd>=0);
    const auto oms_offset=static_cast<off_t>(old_oms.size()-1);
    const auto changed_oms=static_cast<unsigned char>(old_oms.back()^1);
    admissions=0;
    admit_hook=[&] {
      if (++admissions==final_admission)
        assert(::pwrite(oms_fd,&changed_oms,1,oms_offset)==1);
    };
    const auto stale_oms=crossing_recovery::JointEconomicHandoffV1::read(
        risk_ledger,orders,*manifest,registry,sources,checkpoint);
    admit_hook={};
    assert(::pwrite(oms_fd,&old_oms.back(),1,oms_offset)==1 && ::close(oms_fd)==0);
    assert(admissions==final_admission && !stale_oms);
    assert(wal_bytes(gtb)==old_pair && wal_bytes(omj)==old_oms &&
           wal_bytes(inventory_path)==initial_inventory);
    std::filesystem::remove_all(dir);
  }
}

void test_route_aware_registered_directory_restart() {
  using namespace execution;
  using namespace execution_flow;
  char pattern[]="/tmp/gtrader-route-directory-XXXXXX";
  assert(::mkdtemp(pattern));
  const std::filesystem::path dir(pattern);
  const IngressStreamV1 buy_stream{1,90,7,42};
  const IngressStreamV1 sell_stream{1,91,7,43};
  const contracts::ExecutionIntentV1 buy{101,1,10,501,7,99,
      contracts::Side::Buy,110,80,3101};
  const contracts::ExecutionIntentV1 sell{102,1,20,502,7,99,
      contracts::Side::Sell,90,60,3102};
  const auto proposal=crossing::propose(buy,sell,{5,{{1,10,20,7,99}}},
      {7,99,100,11,5},{90,1,99,45,1,5,6,1});
  assert(proposal.proposal);
  const AdmittedPairV1 admitted{*proposal.proposal,1001,1,1002,1,5001,5002};
  const TradeReportV1 buy_fill{{1,1,7,90,1,800,9001,1},501,1001,1,10,
      4001,7,99,contracts::Side::Buy,30,100};
  const TradeReportV1 sell_fill{{2,1,7,91,1,800,9001,1},502,1002,1,20,
      4001,7,99,contracts::Side::Sell,30,100};
  const auto admit=[](const TradeReportV1& report) {
    return report.envelope.causation_id==9001;
  };
  {
    ExecutionIngressJournal buy_ingress(dir/"buy.gtw",buy_stream,{},
        IngressOpenMode::CreateIfMissing,{},admit);
    ExecutionIngressJournal sell_ingress(dir/"sell.gtw",sell_stream,{},
        IngressOpenMode::CreateIfMissing,{},admit);
    assert(buy_ingress.enable_strict_trade_admission());
    assert(sell_ingress.enable_strict_trade_admission());
    DurableIngressSourceRegistry registry(dir/"sources.gts");
    assert(registry.register_source(buy_ingress));
    assert(registry.register_source(sell_ingress));
    const auto cut=registry.capture_cut();
    assert(cut);
    oms::DurableReservationLedger orders(dir/"orders.oms");
    assert(orders.add({1,1001,1,10,7,99,80,contracts::Side::Buy})==oms::Status::Ok);
    assert(orders.add({1,1002,1,20,7,99,60,contracts::Side::Sell})==oms::Status::Ok);
    assert(orders.reserve_pair(1,1,1001,1,1002,1,5001,5002,60)==oms::Status::Ok);
    PairBindingV3 binding{{{admitted,runtime::identity_of(buy_fill.envelope),
        runtime::identity_of(sell_fill.envelope),2},buy_stream.epoch,
        sell_stream.epoch},9001,cut->device,cut->inode,cut->byte_size,
        cut->prefix_crc32,cut->sources.size(),1,1,1,1};
    ems::DurableInternalPairRouteOwnerV1 route(
        internal_pair_route_path(dir,1,binding.route_decision_id));
    assert(route.accept(binding,orders,registry,buy_ingress,sell_ingress));
    const auto route_cut=route.capture_cut();
    assert(route_cut);
    binding.route_file_device=route_cut->device;
    binding.route_file_inode=route_cut->inode;
    binding.route_file_bytes=route_cut->byte_size;
    binding.route_file_crc32=route_cut->prefix_crc32;
    DurablePairRecovery pair(pair_binding_path(dir,binding.scoped.pair),binding);
    assert(pair.healthy() && !pair.checkpointed());
    assert(buy_ingress.commit_raw_trade(buy_fill).status==
        IngressAppendStatus::RawDurable);
    assert(buy_ingress.classify_raw_trade().ack==AckLevel::BusinessApplied);
    assert(sell_ingress.commit_raw_trade(sell_fill).status==
        IngressAppendStatus::RawDurable);
    assert(sell_ingress.classify_raw_trade().ack==AckLevel::BusinessApplied);
    assert(orders.snapshot(1,1001)->executed==0);
  }
  {
    oms::DurableReservationLedger orders(dir/"orders.oms");
    DurableIngressSourceRegistry registry(dir/"sources.gts",
        SourceRegistryOpenMode::RecoverExisting);
    assert(orders.healthy() && registry.healthy());
    const auto without_route=reconcile_registered_pair_directory(dir,orders,
        registry,execution::IngressReconciliationVerifierV1{},admit);
    assert(without_route.scanned && without_route.entries.size()==1 &&
        without_route.entries[0].flow_status==FlowStatus::SourceUnavailable &&
        orders.snapshot(1,1001)->executed==0);
    const auto scan=reconcile_registered_pair_directory(dir,orders,registry,
        dir,{},admit);
    assert(scan.scanned && scan.entries.size()==1 &&
        scan.entries[0].flow_status==FlowStatus::Applied &&
        scan.entries[0].checkpointed);
    assert(orders.snapshot(1,1001)->executed==30);
    const auto replay=reconcile_registered_pair_directory(dir,orders,registry,
        dir,{},admit);
    assert(replay.scanned && replay.entries.size()==1 &&
        replay.entries[0].flow_status==FlowStatus::Replay);
  }
  std::filesystem::remove_all(dir);
}

void test_confirmed_external_rechecks_v9_authority() {
  using namespace execution;
  char pattern[]="/tmp/gtrader-oms-witness-XXXXXX";
  assert(::mkdtemp(pattern));
  const std::filesystem::path dir(pattern);
  const auto ingress_path=dir/"ingress.gtw";
  const auto oms_path=dir/"orders.oms";
  const IngressStreamV1 stream{1,90,7,42};
  const TradeReportV1 fill{{1,1,7,90,1,800,700,1},900,2001,1,10,
      4001,7,99,contracts::Side::Buy,10,100};
  bool authorized=true;
  const auto verify=[&](const TradeReportV1& report,
                        const IngressReconciliationWitnessV1& witness) {
    if (!authorized || report.execution_id!=fill.execution_id ||
        witness.authority_bytes!=std::vector<std::uint8_t>{1})
      return execution::IngressReconciliationVerificationV1(false);
    return execution::IngressReconciliationVerificationV1::
        for_external_reservation(7001);
  };
  write_v9_report(ingress_path,stream,fill,verify);
  oms::DurableReservationLedger orders(oms_path);
  assert(orders.add({1,2001,1,10,7,99,80,contracts::Side::Buy})==oms::Status::Ok);
  assert(orders.reserve_external(70,1,2001,1,7001,60)==oms::Status::Ok);
  const auto confirm=[&](const ExecutionIngressJournal& ingress) {
    return execution_flow::apply_confirmed_external(
        orders,ingress,{1,2001,1,7001},runtime::identity_of(fill.envelope),72);
  };
  const auto reserved=wal_bytes(oms_path);
  {
    ExecutionIngressJournal old_authority(ingress_path,stream,{},
        IngressOpenMode::RecoverExisting,{},{},
        [&](const TradeReportV1& report,const IngressReconciliationWitnessV1& witness) {
          return static_cast<bool>(verify(report,witness));
        });
    assert(old_authority.healthy() && old_authority.durable_report_matches(fill));
    assert(!old_authority.reconciled_external_reservation(fill));
    assert(confirm(old_authority)==execution_flow::FlowStatus::NotCommitted);
    assert(wal_bytes(oms_path)==reserved);
  }
  {
    ExecutionIngressJournal ingress(ingress_path,stream,{},
        IngressOpenMode::RecoverExisting,{},{},verify);
    assert(ingress.durable_report_matches(fill));
    authorized=false;
    assert(ingress.healthy() && !ingress.durable_report_matches(fill));
    assert(confirm(ingress)==execution_flow::FlowStatus::NotCommitted);
    assert(wal_bytes(oms_path)==reserved);
    const auto after_denial=orders.snapshot(1,2001);
    assert(after_denial && after_denial->executed==0 && after_denial->external==60);

    authorized=true;
    assert(confirm(ingress)==execution_flow::FlowStatus::Applied);
    assert(confirm(ingress)==execution_flow::FlowStatus::Replay);
    const auto applied=wal_bytes(oms_path);
    assert(applied!=reserved);
    authorized=false;
    assert(confirm(ingress)==execution_flow::FlowStatus::NotCommitted);
    assert(wal_bytes(oms_path)==applied);
    const auto after_replay=orders.snapshot(1,2001);
    assert(after_replay && after_replay->executed==10 && after_replay->external==50);
  }
  std::filesystem::remove_all(dir);
}

void test_internal_pair_rejects_v9_external_evidence() {
  using namespace execution;
  using namespace execution_flow;
  const contracts::ExecutionIntentV1 buy{101,1,10,501,7,99,
      contracts::Side::Buy,110,80,3101};
  const contracts::ExecutionIntentV1 sell{102,1,20,502,7,99,
      contracts::Side::Sell,90,60,3102};
  const auto proposal=crossing::propose(buy,sell,{5,{{1,10,20,7,99}}},
      {7,99,100,11,5},{90,1,99,45,1,5,6,1});
  assert(proposal.proposal);
  const AdmittedPairV1 admitted{*proposal.proposal,1001,1,1002,1,5001,5002};
  const IngressStreamV1 buy_stream{1,90,7,42},sell_stream{1,91,7,43};
  const TradeReportV1 buy_fill{{1,1,7,90,1,800,700,1},501,1001,1,10,4001,7,99,
      contracts::Side::Buy,10,100};
  const TradeReportV1 sell_fill{{2,1,7,91,1,800,700,1},502,1002,1,20,4001,7,99,
      contracts::Side::Sell,10,100};
  const auto buy_event=runtime::identity_of(buy_fill.envelope);
  const auto sell_event=runtime::identity_of(sell_fill.envelope);
  const PairBindingV2 binding{{admitted,buy_event,sell_event,2},
                              buy_stream.epoch,sell_stream.epoch};
  for (const bool reconciled_buy : {true,false}) {
    char pattern[]="/tmp/gtrader-pair-witness-XXXXXX";
    assert(::mkdtemp(pattern));
    const std::filesystem::path dir(pattern);
    const auto reconciled_stream=reconciled_buy ? buy_stream : sell_stream;
    const auto& reconciled_fill=reconciled_buy ? buy_fill : sell_fill;
    const auto verify=[&](const TradeReportV1& report,
                          const IngressReconciliationWitnessV1& witness) {
      return report.execution_id==reconciled_fill.execution_id &&
          witness.authority_bytes==std::vector<std::uint8_t>{1};
    };
    write_v9_report(dir/"v9.gtw",reconciled_stream,reconciled_fill,verify);
    {
      ExecutionIngressJournal reconciled(dir/"v9.gtw",reconciled_stream,{},
          IngressOpenMode::RecoverExisting,{},{},verify);
      ExecutionIngressJournal ordinary(dir/"ordinary.gtw",
          reconciled_buy ? sell_stream : buy_stream);
      assert(reconciled.recovered_via_reconciliation(1) &&
             reconciled.durable_report_matches(reconciled_fill));
      assert(ordinary.append(reconciled_buy ? sell_fill : buy_fill).ack==
             AckLevel::BusinessApplied);
      const auto& buy_ingress=reconciled_buy ? reconciled : ordinary;
      const auto& sell_ingress=reconciled_buy ? ordinary : reconciled;
      const auto oms_path=dir/"oms.wal",pair_path=dir/"pair.gtb";
      oms::DurableReservationLedger orders(oms_path);
      assert(orders.add({1,1001,1,10,7,99,80,contracts::Side::Buy})==oms::Status::Ok);
      assert(orders.add({1,1002,1,20,7,99,60,contracts::Side::Sell})==oms::Status::Ok);
      assert(orders.reserve_pair(1,1,1001,1,1002,1,5001,5002,60)==oms::Status::Ok);
      DurablePairRecovery pair(pair_path,binding);
      assert(pair.healthy() && !pair.checkpointed());
      const auto oms_before=wal_bytes(oms_path);
      const auto pair_before=wal_bytes(pair_path);
      assert(pair.reconcile(orders,buy_ingress,sell_ingress)==FlowStatus::Mismatch);
      assert(!pair.checkpointed() && wal_bytes(pair_path)==pair_before);
      assert(wal_bytes(oms_path)==oms_before);
      for (const auto order_id : {1001u,1002u}) {
        const auto snapshot=orders.snapshot(1,order_id);
        assert(snapshot && snapshot->internal==60 && snapshot->executed==0);
      }

      // Represent an OMS fill already written by the old confirmation path.
      assert(orders.apply_pair_fill(2,1,5001,5002,501,502,10)==oms::Status::Ok);
      const auto applied=wal_bytes(oms_path);
      assert(verify_confirmed_pair(orders,buy_ingress,sell_ingress,admitted,
          buy_event,sell_event,2)==FlowStatus::Mismatch);
      assert(pair.reconcile(orders,buy_ingress,sell_ingress)==FlowStatus::Mismatch);
      assert(!pair.checkpointed() && wal_bytes(pair_path)==pair_before);
      assert(wal_bytes(oms_path)==applied);

      // Checkpoint the same binding with ordinary evidence, then reopen it
      // with the V9 leg. A prior OMS result cannot verify that substituted leg.
      const auto historical_path=dir/"historical.gtb";
      {
        ExecutionIngressJournal legacy(dir/"legacy.gtw",reconciled_stream);
        assert(legacy.append(reconciled_fill).ack==AckLevel::BusinessApplied);
        DurablePairRecovery historical(historical_path,binding);
        assert(historical.reconcile(orders,reconciled_buy ? legacy : ordinary,
            reconciled_buy ? ordinary : legacy)==FlowStatus::Replay);
        assert(historical.checkpointed());
      }
      const auto checkpoint=wal_bytes(historical_path);
      const auto oms_after_ordinary_replay=wal_bytes(oms_path);
      DurablePairRecovery historical(historical_path,std::nullopt,
                                     PairOpenMode::RecoverExisting);
      assert(historical.healthy() && historical.checkpointed());
      assert(historical.reconcile(orders,buy_ingress,sell_ingress)==
             FlowStatus::Mismatch);
      assert(wal_bytes(historical_path)==checkpoint);
      assert(wal_bytes(oms_path)==oms_after_ordinary_replay);
    }
    std::filesystem::remove_all(dir);
  }
}

} // namespace

int main() {
  test_new_pair_binding_requires_durable_route_proof();
  test_legacy_pair_requires_independent_route_after_restart();
  test_route_aware_registered_directory_restart();
  test_confirmed_pair_rechecks_v8_authority();
  test_confirmed_external_rechecks_v8_authority();
  test_confirmed_external_rechecks_v9_authority();
  test_internal_pair_rejects_v9_external_evidence();
  const contracts::ExecutionIntentV1 buy{101,1,10,501,7,99,
      contracts::Side::Buy,110,80,3101};
  const contracts::ExecutionIntentV1 sell{102,1,20,502,7,99,
      contracts::Side::Sell,90,60,3102};
  const crossing::PolicySnapshotV1 policy{5,{{1,10,20,7,99}}};
  const crossing::ReferencePriceV1 price{7,99,100,11,5};
  const runtime::EventEnvelopeV1 audit{90,1,99,45,1,5,6,1};
  const auto proposal = crossing::propose(buy,sell,policy,price,audit);
  assert(proposal.decision == crossing::Decision::Candidate);
  assert(proposal.proposal && proposal.proposal->quantity_lots == 60);

  oms::ReservationLedger orders;
  assert(orders.add({1,1001,1,10,7,99,80,contracts::Side::Buy}) == oms::Status::Ok);
  assert(orders.add({1,1002,1,20,7,99,60,contracts::Side::Sell}) == oms::Status::Ok);
  assert(orders.reserve_pair(1,1,1001,1,1002,1,5001,5002,60) == oms::Status::Ok);
  assert(orders.reserve_external(2,1,1001,1,6001,21) == oms::Status::NoCapacity);

  const auto path = std::filesystem::temp_directory_path() /
      ("gtrader-flow-" + std::to_string(::getpid()) + ".wal");
  const execution::IngressStreamV1 stream{1,90,7,42};
  const execution_flow::AdmittedPairV1 admitted{
      *proposal.proposal,1001,1,1002,1,5001,5002};
  auto make_report = [](std::uint64_t event, std::uint64_t seq,
                        std::uint64_t execution_id, std::uint64_t order,
                        std::uint64_t account, contracts::Side side,
                        std::uint64_t lots) {
    return execution::TradeReportV1{
        {event,1,7,90,seq,800,700,1},execution_id,order,1,account,
        4001,7,99,side,lots,100};
  };
  {
    execution::ExecutionIngressJournal ingress(path,stream);
    const auto b1 = make_report(1,10,501,1001,10,contracts::Side::Buy,30);
    const auto s1 = make_report(2,11,502,1002,20,contracts::Side::Sell,30);
    const auto buy_event = runtime::identity_of(b1.envelope);
    const auto sell_event = runtime::identity_of(s1.envelope);
    assert(execution_flow::apply_confirmed_pair(orders,ingress,admitted,
        buy_event,sell_event,3) == execution_flow::FlowStatus::NotCommitted);
    assert(ingress.append(b1).ack == execution::AckLevel::BusinessApplied);
    assert(execution_flow::apply_confirmed_pair(orders,ingress,admitted,
        buy_event,sell_event,3) == execution_flow::FlowStatus::NotCommitted);
    assert(ingress.append(s1).ack == execution::AckLevel::BusinessApplied);
    assert(execution_flow::apply_confirmed_pair(orders,ingress,admitted,
        sell_event,buy_event,6) == execution_flow::FlowStatus::Mismatch);
    execution_flow::FlowStatus applied{};
    oms::Status external{};
    std::thread internal_route([&] {
      applied = execution_flow::apply_confirmed_pair(orders,ingress,admitted,
          buy_event,sell_event,3);
    });
    std::thread external_route([&] {
      external = orders.reserve_external(8,1,1001,1,6001,20);
    });
    internal_route.join();
    external_route.join();
    assert(applied == execution_flow::FlowStatus::Applied);
    assert(external == oms::Status::Ok);
    assert(orders.snapshot(1,1001)->internal == 30);
    assert(orders.snapshot(1,1001)->executed == 30);
    assert(orders.snapshot(1,1001)->external == 20);
    assert(orders.snapshot(1,1001)->available() == 0);
    assert(orders.snapshot(1,1002)->executed == 30);
    assert(ingress.append(b1).status == execution::IngressAppendStatus::Replay);
    assert(execution_flow::apply_confirmed_pair(orders,ingress,admitted,
        buy_event,sell_event,4) == execution_flow::FlowStatus::Replay);
    assert(orders.apply_pair_fill(5,1,5001,5002,501,502,31) ==
           oms::Status::IdempotencyConflict);
    const auto b2 = make_report(3,12,503,1001,10,contracts::Side::Buy,30);
    const auto s2 = make_report(4,13,504,1002,20,contracts::Side::Sell,30);
    assert(ingress.append(b2).ack == execution::AckLevel::BusinessApplied);
    assert(ingress.append(s2).ack == execution::AckLevel::BusinessApplied);
    assert(execution_flow::apply_confirmed_pair(orders,ingress,admitted,
        runtime::identity_of(b2.envelope),runtime::identity_of(s2.envelope),7) ==
        execution_flow::FlowStatus::Applied);
    assert(orders.snapshot(1,1001)->internal == 0);
    assert(orders.snapshot(1,1001)->executed == 60);
    assert(orders.snapshot(1,1001)->available() == 0);
    assert(orders.snapshot(1,1002)->executed == 60);
    assert(orders.snapshot(1,1002)->available() == 0);
  }
  execution::ExecutionIngressJournal recovered(path,stream);
  assert(recovered.healthy() && recovered.ledger().size() == 4);
  assert(orders.add({1,1003,1,10,7,99,80,contracts::Side::Buy}) == oms::Status::Ok);
  assert(orders.add({1,1004,1,20,7,99,60,contracts::Side::Sell}) == oms::Status::Ok);
  assert(orders.reserve_pair(9,1,1003,1,1004,1,5003,5004,60) == oms::Status::Ok);
  assert(orders.request_cancel_pair(10,1,5003,5004) == oms::Status::Ok);
  assert(orders.snapshot(1,1003)->internal == 60);
  assert(orders.reserve_external(11,1,1003,1,6003,21) == oms::Status::NoCapacity);
  const auto late_buy = make_report(5,14,505,1003,10,contracts::Side::Buy,10);
  const auto late_sell = make_report(6,15,506,1004,20,contracts::Side::Sell,10);
  assert(recovered.append(late_buy).ack == execution::AckLevel::BusinessApplied);
  assert(recovered.append(late_sell).ack == execution::AckLevel::BusinessApplied);
  const execution_flow::AdmittedPairV1 late_admitted{
      *proposal.proposal,1003,1,1004,1,5003,5004};
  assert(execution_flow::apply_confirmed_pair(orders,recovered,late_admitted,
      runtime::identity_of(late_buy.envelope),
      runtime::identity_of(late_sell.envelope),12) ==
      execution_flow::FlowStatus::Applied);
  assert(orders.snapshot(1,1003)->internal == 50);
  assert(orders.snapshot(1,1003)->executed == 10);
  assert(orders.confirm_cancel_pair(13,1,5003,5004) == oms::Status::Ok);
  assert(orders.snapshot(1,1003)->internal == 0);
  assert(orders.snapshot(1,1003)->cancelled == 50);
  assert(orders.snapshot(1,1003)->available() == 20);
  std::filesystem::remove(path);

  const auto external_oms_path = std::filesystem::temp_directory_path() /
      ("gtrader-flow-external-oms-" + std::to_string(::getpid()) + ".wal");
  const auto external_ingress_path = std::filesystem::temp_directory_path() /
      ("gtrader-flow-external-ingress-" + std::to_string(::getpid()) + ".wal");
  const auto external_report = make_report(20,20,900,2001,10,
      contracts::Side::Buy,10);
  {
    oms::DurableReservationLedger external_oms(external_oms_path);
    execution::ExecutionIngressJournal external_ingress(external_ingress_path,stream);
    assert(external_oms.add({1,2001,1,10,7,99,80,contracts::Side::Buy}) ==
           oms::Status::Ok);
    assert(external_oms.reserve_external(70,1,2001,1,7001,60) == oms::Status::Ok);
    assert(external_oms.request_cancel_external(71,1,7001) == oms::Status::Ok);
    const execution_flow::AdmittedExternalV1 route{1,2001,1,7001};
    const auto event = runtime::identity_of(external_report.envelope);
    assert(execution_flow::apply_confirmed_external(external_oms,external_ingress,
        route,event,72) == execution_flow::FlowStatus::NotCommitted);
    assert(external_ingress.append(external_report).ack ==
           execution::AckLevel::BusinessApplied);
    assert(execution_flow::apply_confirmed_external(external_oms,external_ingress,
        {1,2001,1,9999},event,75) == execution_flow::FlowStatus::Mismatch);
    assert(execution_flow::apply_confirmed_external(external_oms,external_ingress,
        route,event,72) == execution_flow::FlowStatus::Applied);
    assert(external_oms.snapshot(1,2001)->external == 50);
  }
  {
    oms::DurableReservationLedger external_oms(external_oms_path);
    execution::ExecutionIngressJournal external_ingress(external_ingress_path,stream);
    const execution_flow::AdmittedExternalV1 route{1,2001,1,7001};
    assert(execution_flow::apply_confirmed_external(external_oms,external_ingress,
        route,runtime::identity_of(external_report.envelope),73) ==
        execution_flow::FlowStatus::Replay);
    assert(external_oms.confirm_cancel_external(74,1,7001) == oms::Status::Ok);
    assert(external_oms.snapshot(1,2001)->executed == 10);
    assert(external_oms.snapshot(1,2001)->cancelled == 50);
    const auto delayed = make_report(21,21,901,2001,10,
        contracts::Side::Buy,5);
    assert(external_ingress.append(delayed).ack ==
           execution::AckLevel::BusinessApplied);
    assert(execution_flow::apply_confirmed_external(external_oms,external_ingress,
        route,runtime::identity_of(delayed.envelope),76) ==
        execution_flow::FlowStatus::Applied);
    assert(external_oms.snapshot(1,2001)->executed == 15);
    assert(external_oms.snapshot(1,2001)->cancelled == 45);
  }
  {
    oms::DurableReservationLedger recovered(external_oms_path);
    assert(recovered.healthy());
    assert(recovered.snapshot(1,2001)->executed == 15);
    assert(recovered.snapshot(1,2001)->cancelled == 45);
  }
  std::filesystem::remove(external_oms_path);
  std::filesystem::remove(external_ingress_path);
}

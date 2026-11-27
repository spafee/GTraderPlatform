#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {
std::atomic<bool> inject{false};
std::atomic<int> calls{0};
dev_t target_device{};
ino_t target_inode{};
}

extern "C" int fsync(int descriptor) {
  struct stat info{};
  if (inject.load() && ::fstat(descriptor,&info)==0 &&
      info.st_dev==target_device && info.st_ino==target_inode) {
    ++calls;
    errno=EIO;
    return -1;
  }
  using Sync=int (*)(int);
  static const Sync real=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"fsync");
    Sync result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  return real ? real(descriptor) : -1;
}

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-risk-fsync-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto ingress_path=dir/"fills.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto risk_path=dir/"risk.grk";
  const execution::IngressStreamV1 stream{1,90,7,42};
  const contracts::ExecutionIntentV1 intent{
      100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(ingress.healthy() && registry.register_source(ingress));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  std::uintmax_t confirmed_size{};
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry);
    assert(risk.healthy() && risk.set_limit({1,10,99},5));
    confirmed_size=std::filesystem::file_size(risk_path);
    struct stat info{};
    assert(::stat(risk_path.c_str(),&info)==0);
    target_device=info.st_dev; target_inode=info.st_ino;
    inject=true;
    const auto result=risk.admit(1,intent);
    inject=false;
    assert(calls==1);
    assert(result.status==risk::AdmissionStatusV1::DurabilityError);
    assert(!result.admission && !risk.healthy());
    assert(!risk.reserved_lots({1,10,99}));
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 recovered(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.reserved_lots({1,10,99})==4);
    const auto replay=recovered.admit(1,intent);
    assert(replay.status==risk::AdmissionStatusV1::Replay);
    assert(replay.admission && replay.admission->token==1);
  }
  std::filesystem::resize_file(risk_path,confirmed_size);
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 recovered(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    assert(recovered.healthy() && recovered.reserved_lots({1,10,99})==0);
    const auto first=recovered.admit(1,intent);
    assert(first.status==risk::AdmissionStatusV1::Accepted);
    assert(first.admission && first.admission->token==1);
  }
  const auto oms_path=dir/"orders.omj";
  const execution::TradeReportV1 fill{
      {700,1,7,90,10,100,70,1},500,901,1,10,4001,7,99,
      contracts::Side::Buy,4,100};
  std::uintmax_t before_binding{};
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest && registry.healthy());
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    auto sources=execution_flow::open_registered_sources(registry);
    assert(risk.healthy() && oms.healthy() && sources);
    assert(risk.bind_route(1,901,1,801));
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(11,1,901,1,801,4)==oms::Status::Ok);
    assert((*sources)[0]->append(fill).ack==execution::AckLevel::BusinessApplied);
    before_binding=std::filesystem::file_size(risk_path);
    calls=0; inject=true;
    const bool acknowledged=risk.register_fill(1,12,fill,oms,*(*sources)[0]);
    inject=false;
    assert(!acknowledged && calls==1 && !risk.healthy());
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 recovered(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    auto sources=execution_flow::open_registered_sources(registry);
    assert(recovered.healthy() && oms.healthy() && sources);
    const auto pending=recovered.discover_unreconciled(oms,*sources);
    assert(pending && pending->size()==1 &&
           pending->front().side==risk::PendingFillSideV1::MissingBoth &&
           pending->front().oms_command_id==12);
  }
  std::filesystem::resize_file(risk_path,before_binding);
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 recovered(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    auto sources=execution_flow::open_registered_sources(registry);
    assert(recovered.healthy() && oms.healthy() && sources);
    assert(!recovered.discover_unreconciled(oms,*sources));
  }
  const auto cancel_dir=dir/"cancel";
  std::filesystem::create_directory(cancel_dir);
  const auto cancel_ingress=cancel_dir/"cancel.gtw";
  const auto cancel_registry=cancel_dir/"sources.gts";
  const auto cancel_manifest=cancel_dir/"sources.gtm";
  const auto cancel_risk=cancel_dir/"risk.grk";
  const auto cancel_oms=cancel_dir/"oms.omj";
  const execution::IngressStreamV1 cancel_stream{1,94,11,46};
  const contracts::ExternalCancelConfirmedV1 cancel{
      {901,1,11,94,1,301,1001,1},7,5001,8001,12,
      10,701,1,711,99,contracts::Side::Buy,4};
  {
    execution::ExecutionIngressJournal source(cancel_ingress,cancel_stream);
    execution_flow::DurableIngressSourceRegistry sources(cancel_registry);
    assert(source.healthy() && sources.register_source(source));
    assert(execution_flow::DurableSourceManifestV1::publish(
        cancel_manifest,1,sources,{cancel_stream}));
  }
  std::uintmax_t before_cancel_binding{};
  std::uintmax_t before_cancel_transfer{};
  {
    execution_flow::DurableIngressSourceRegistry sources(
        cancel_registry,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        cancel_manifest);
    assert(manifest && sources.healthy());
    risk::DurableQuantityRiskLedgerV1 risk(cancel_risk,*manifest,sources);
    oms::DurableReservationLedger oms(cancel_oms);
    execution::ExecutionIngressJournal ingress(
        cancel_ingress,cancel_stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(risk.healthy() && oms.healthy() && ingress.healthy());
    assert(risk.set_limit({1,10,99},5));
    assert(risk.admit(1,intent).admission);
    assert(risk.bind_route(1,701,1,711));
    assert(oms.add({1,701,1,10,7,99,4,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(11,1,701,1,711,4)==oms::Status::Ok);
    assert(oms.request_cancel_external(12,1,711)==oms::Status::Ok);
    assert(ingress.append_cancel_confirmed(cancel).ack==
           execution::AckLevel::BusinessApplied);
    before_cancel_binding=std::filesystem::file_size(cancel_risk);
    struct stat info{};
    assert(::stat(cancel_risk.c_str(),&info)==0);
    target_device=info.st_dev; target_inode=info.st_ino;
    calls=0; inject=true;
    const auto acknowledged=risk.register_cancel(1,13,cancel,oms,ingress);
    inject=false;
    assert(!acknowledged && calls==1 && !risk.healthy());
  }
  {
    execution_flow::DurableIngressSourceRegistry sources(
        cancel_registry,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        cancel_manifest);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 risk(
        cancel_risk,*manifest,sources,risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(cancel_oms);
    execution::ExecutionIngressJournal ingress(
        cancel_ingress,cancel_stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(risk.healthy() && oms.healthy() && ingress.healthy());
    assert(risk.register_cancel(1,13,cancel,oms,ingress));
    assert(oms.confirm_cancel_external_v2(13,cancel)==oms::Status::Ok);
    before_cancel_transfer=std::filesystem::file_size(cancel_risk);
    calls=0; inject=true;
    const auto result=risk.transfer_cancel(1,cancel,ingress);
    inject=false;
    assert(result==risk::CancelStatusV1::DurabilityError &&
           calls==1 && !risk.healthy());
  }
  {
    execution_flow::DurableIngressSourceRegistry sources(
        cancel_registry,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        cancel_manifest);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 risk(
        cancel_risk,*manifest,sources,risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(cancel_oms);
    assert(risk.healthy() && oms.healthy() && risk.oms_consistent(oms));
    assert(risk.reserved_lots({1,10,99})==4);
  }
  std::filesystem::resize_file(cancel_risk,before_cancel_transfer);
  {
    execution_flow::DurableIngressSourceRegistry sources(
        cancel_registry,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        cancel_manifest);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 risk(
        cancel_risk,*manifest,sources,risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(cancel_oms);
    assert(risk.healthy() && oms.healthy() && !risk.oms_consistent(oms));
  }
  std::filesystem::resize_file(cancel_risk,before_cancel_binding);
  {
    execution_flow::DurableIngressSourceRegistry sources(
        cancel_registry,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        cancel_manifest);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 risk(
        cancel_risk,*manifest,sources,risk::RiskJournalOpenModeV1::RecoverExisting);
    execution::ExecutionIngressJournal ingress(
        cancel_ingress,cancel_stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(risk.healthy() && ingress.healthy());
    assert(risk.transfer_cancel(1,cancel,ingress)==
           risk::CancelStatusV1::UnconfirmedFact);
  }
  std::filesystem::remove_all(dir);
}

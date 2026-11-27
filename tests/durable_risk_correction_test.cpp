#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/risk/external_correction_reconciler_v1.hpp>
#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>
#include <gtrader/execution/durable_correction_journal_v2.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {
std::atomic<bool> fail_risk_sync{false};
dev_t risk_device{};
ino_t risk_inode{};
}
extern "C" int fsync(int descriptor) {
  struct stat info{};
  if (fail_risk_sync.load() && ::fstat(descriptor,&info)==0 &&
      info.st_dev==risk_device && info.st_ino==risk_inode) {
    fail_risk_sync=false;
    errno=EIO;
    return -1;
  }
  using Sync=int (*)(int);
  static const Sync real_sync=[] {
    const void* symbol=::dlsym(RTLD_NEXT,"fsync");
    Sync result{};
    static_assert(sizeof(result)==sizeof(symbol));
    std::memcpy(&result,&symbol,sizeof(result));
    return result;
  }();
  return real_sync ? real_sync(descriptor) : -1;
}

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-durable-risk-correction-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const execution::IngressStreamV1 stream{1,90,7,42};
  const contracts::ExecutionIntentV1 intent{
      100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
  const execution::TradeReportV1 fill{
      {700,1,7,90,10,100,70,1},500,901,1,10,4001,7,99,
      contracts::Side::Buy,4,90};
  execution::ExecutionCorrectionV2 reverse{
      701,1,7,90,42,11,900,700,{1,7,4001,500},0,1,
      execution::CorrectionKindV2::Reverse};
  reverse.source_key={1,90,7,42,701};
  reverse.target_source_key={1,90,7,42,700};
  const auto wal_path=dir/"fills.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto risk_path=dir/"risk.grk";
  const auto fault_path=dir/"fault-risk.grk";
  const auto auto_path=dir/"auto-risk.grk";
  const auto oms_path=dir/"orders.omj";
  const auto correction_path=dir/"corrections.gtc";
  const auto recovery_path=dir/"corrections.gtr";
  {
    execution::ExecutionIngressJournal ingress(wal_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(ingress.healthy() && registry.register_source(ingress));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  execution::CorrectionFileIdentityV2 correction_identity{};
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    oms::DurableReservationLedger oms(oms_path);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry);
    risk::DurableQuantityRiskLedgerV1 fault_risk(fault_path,*manifest,registry);
    risk::DurableQuantityRiskLedgerV1 auto_risk(auto_path,*manifest,registry);
    execution::ExecutionIngressJournal ingress(
        wal_path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(risk.healthy() && risk.set_limit({1,10,99},5));
    assert(fault_risk.healthy() && fault_risk.set_limit({1,10,99},5));
    assert(auto_risk.healthy() && auto_risk.set_limit({1,10,99},5));
    assert(risk.admit(1,intent).admission);
    assert(fault_risk.admit(1,intent).admission);
    assert(auto_risk.admit(1,intent).admission);
    assert(risk.bind_route(1,901,1,801));
    assert(fault_risk.bind_route(1,901,1,801));
    assert(auto_risk.bind_route(1,901,1,801));
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
    assert(oms.reserve_external(2,1,901,1,801,4)==oms::Status::Ok);
    assert(ingress.append(fill).ack==execution::AckLevel::BusinessApplied);
    assert(risk.register_fill(1,3,fill,oms,ingress));
    assert(fault_risk.register_fill(1,3,fill,oms,ingress));
    assert(auto_risk.register_fill(1,3,fill,oms,ingress));
    assert(oms.apply_external_fill_v2(3,1,7,4001,801,500,4)==oms::Status::Ok);
    assert(risk.consume_fill(1,fill,ingress)==risk::ConsumeStatusV1::Applied);
    assert(fault_risk.consume_fill(1,fill,ingress)==
           risk::ConsumeStatusV1::Applied);
    assert(auto_risk.consume_fill(1,fill,ingress)==
           risk::ConsumeStatusV1::Applied);
    assert(ingress.commit_raw_correction(reverse).ack==
           execution::AckLevel::DurableCommitted);
    {
      execution::DurableCorrectionJournalV2 initial(correction_path);
      assert(initial.healthy() && initial.commit(reverse)==
             execution::CorrectionStatusV2::DurableCommitted);
      assert(initial.file_identity());
      correction_identity=*initial.file_identity();
    }
    execution::DurableCorrectionJournalV2 corrections(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        correction_identity);
    const execution_flow::CorrectionBindingV2 logical{
        reverse.target,reverse.target_source_key,reverse.source_key,900,5};
    const auto binding=execution_flow::bind_correction_file(logical,corrections);
    assert(binding);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path,*binding);
    assert(risk::ExternalCorrectionReconcilerV1::reconcile(
        1,fill,reverse,ingress,corrections,recovery,oms,auto_risk)==
           risk::CorrectionReconcileStatusV1::Applied);
    assert(auto_risk.reserved_lots({1,10,99})==4);
    assert(risk::ExternalCorrectionReconcilerV1::reconcile(
        1,fill,reverse,ingress,corrections,recovery,oms,auto_risk)==
           risk::CorrectionReconcileStatusV1::Replay);
    assert(recovery.reconcile(ingress,corrections,oms)==
           execution_flow::CorrectionFlowStatusV2::Replay);
    const auto saved_before_apply=dir/"pre-apply-wal.gtw";
    std::filesystem::copy_file(wal_path,saved_before_apply);
    std::filesystem::resize_file(wal_path,
        std::filesystem::file_size(wal_path)-1);
    assert(risk.apply_correction(1,fill,ingress,reverse,corrections,
                                 recovery,oms)==
           risk::RiskCorrectionStatusV1::EvidenceUnavailable);
    std::filesystem::copy_file(saved_before_apply,wal_path,
        std::filesystem::copy_options::overwrite_existing);
    std::filesystem::remove(saved_before_apply);
    struct stat risk_stat{};
    assert(::stat(fault_path.c_str(),&risk_stat)==0);
    risk_device=risk_stat.st_dev;
    risk_inode=risk_stat.st_ino;
    fail_risk_sync=true;
    assert(fault_risk.apply_correction(1,fill,ingress,reverse,corrections,
                                       recovery,oms)==
           risk::RiskCorrectionStatusV1::DurabilityError);
    assert(!fail_risk_sync && !fault_risk.healthy() &&
           !fault_risk.reserved_lots({1,10,99}));
    assert(risk::ExternalCorrectionReconcilerV1::reconcile(
        1,fill,reverse,ingress,corrections,recovery,oms,risk)==
           risk::CorrectionReconcileStatusV1::Applied);
    assert(risk.reserved_lots({1,10,99})==4);
    assert(risk.apply_correction(1,fill,ingress,reverse,corrections,
                                 recovery,oms)==
           risk::RiskCorrectionStatusV1::Replay);
    assert(risk::ExternalCorrectionReconcilerV1::reconcile(
        1,fill,reverse,ingress,corrections,recovery,oms,risk)==
           risk::CorrectionReconcileStatusV1::Replay);
    const auto saved_wal=dir/"saved-live-wal.gtw";
    std::filesystem::copy_file(wal_path,saved_wal);
    std::filesystem::resize_file(wal_path,
        std::filesystem::file_size(wal_path)-1);
    assert(!risk.reserved_lots({1,10,99}) &&
           !risk.journal_position());
    std::filesystem::copy_file(saved_wal,wal_path,
        std::filesystem::copy_options::overwrite_existing);
    std::filesystem::remove(saved_wal);
    assert(risk.reserved_lots({1,10,99})==4);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    std::unique_ptr<risk::DurableQuantityRiskLedgerV1> risk;
    {
      oms::DurableReservationLedger oms(oms_path);
      execution::DurableCorrectionJournalV2 corrections(
          correction_path,
          execution::CorrectionJournalOpenModeV2::RecoverExisting,
          correction_identity);
      execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path);
      const risk::RiskCorrectionEvidenceV1 evidence{
          nullptr,&corrections,&recovery,&oms};
      risk=std::make_unique<risk::DurableQuantityRiskLedgerV1>(
          risk_path,*manifest,registry,
          risk::RiskJournalOpenModeV1::RecoverExisting,
          std::vector<risk::RiskCorrectionEvidenceV1>{evidence});
      assert(risk->healthy());
    }
    assert(risk->reserved_lots({1,10,99})==4);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    oms::DurableReservationLedger oms(oms_path);
    execution::DurableCorrectionJournalV2 corrections(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        correction_identity);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path);
    risk::RiskCorrectionEvidenceV1 evidence{
        nullptr,&corrections,&recovery,&oms};
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{evidence});
    assert(risk.healthy() && risk.reserved_lots({1,10,99})==4);
    execution::ExecutionIngressJournal ingress(
        wal_path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(risk.apply_correction(1,fill,ingress,reverse,corrections,
                                 recovery,oms)==
           risk::RiskCorrectionStatusV1::Replay);
    auto changed=reverse;
    changed.revision=2;
    assert(risk.apply_correction(1,fill,ingress,changed,corrections,
                                 recovery,oms)!=
           risk::RiskCorrectionStatusV1::Replay);
    changed=reverse;
    changed.target.execution_id=501;
    assert(risk.apply_correction(1,fill,ingress,changed,corrections,
                                 recovery,oms)!=
           risk::RiskCorrectionStatusV1::Applied);
    const auto saved_wal=dir/"saved-recovered-wal.gtw";
    std::filesystem::copy_file(wal_path,saved_wal);
    std::filesystem::resize_file(wal_path,
        std::filesystem::file_size(wal_path)-1);
    assert(!risk.reserved_lots({1,10,99}));
    std::filesystem::copy_file(saved_wal,wal_path,
        std::filesystem::copy_options::overwrite_existing);
    std::filesystem::remove(saved_wal);
    assert(risk.reserved_lots({1,10,99})==4);
    const auto moved=dir/"live-detached.gtc";
    std::filesystem::rename(correction_path,moved);
    std::filesystem::copy_file(moved,correction_path);
    assert(!risk.reserved_lots({1,10,99}) &&
           !risk.journal_position());
    std::filesystem::remove(correction_path);
    std::filesystem::rename(moved,correction_path);
    assert(risk.reserved_lots({1,10,99})==4);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    oms::DurableReservationLedger oms(oms_path);
    execution::DurableCorrectionJournalV2 corrections(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        correction_identity);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path);
    const risk::RiskCorrectionEvidenceV1 evidence{
        nullptr,&corrections,&recovery,&oms};
    risk::DurableQuantityRiskLedgerV1 recovered(
        fault_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{evidence});
    assert(recovered.healthy() && recovered.reserved_lots({1,10,99})==4);
  }
  const auto recovers=[&] {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    oms::DurableReservationLedger oms(oms_path);
    execution::DurableCorrectionJournalV2 corrections(
        correction_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
        correction_identity);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path);
    const risk::RiskCorrectionEvidenceV1 evidence{
        nullptr,&corrections,&recovery,&oms};
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{evidence});
    return risk.healthy() && risk.reserved_lots({1,10,99})==4;
  };
  assert(recovers());
  for (const auto& path:{wal_path,correction_path,recovery_path,oms_path}) {
    const auto moved=dir/(path.filename().string()+".moved");
    std::filesystem::rename(path,moved);
    std::filesystem::copy_file(moved,path);
    assert(!recovers());
    std::filesystem::remove(path);
    std::filesystem::rename(moved,path);
    assert(recovers());
  }
  {
    const auto saved=dir/"saved-risk.grk";
    std::filesystem::copy_file(risk_path,saved);
    std::filesystem::resize_file(risk_path,
        std::filesystem::file_size(risk_path)-1);
    assert(!recovers());
    std::filesystem::copy_file(saved,risk_path,
        std::filesystem::copy_options::overwrite_existing);
    assert(recovers());
    std::fstream file(risk_path,std::ios::binary|std::ios::in|std::ios::out);
    file.seekg(-12,std::ios::end);
    const auto pos=file.tellg();
    char changed{};
    file.read(&changed,1);
    changed^=1;
    file.seekp(pos);
    file.write(&changed,1);
    file.close();
    assert(!recovers());
    std::filesystem::copy_file(saved,risk_path,
        std::filesystem::copy_options::overwrite_existing);
    std::filesystem::remove(saved);
    assert(recovers());
  }
  std::filesystem::remove_all(dir);
}

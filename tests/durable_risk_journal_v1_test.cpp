#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <string>
#include <unistd.h>

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-durable-risk-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto ingress_path=dir/"fills.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto risk_path=dir/"risk.grk";
  const execution::IngressStreamV1 stream{1,90,7,42};
  const contracts::ExecutionIntentV1 intent{
      100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
  const execution::TradeReportV1 fill{
      {700,1,7,90,10,100,70,1},500,901,1,10,4001,7,99,
      contracts::Side::Buy,4,100};
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(ingress.healthy() && registry.register_source(ingress));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest && registry.healthy());
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry);
    const auto empty_cut=risk.journal_position();
    assert(empty_cut && (*empty_cut)[2]==0);
    assert(risk.healthy() && risk.set_limit({1,10,99},5));
    const auto limit_cut=risk.journal_position();
    assert(limit_cut && (*limit_cut)[0]==(*empty_cut)[0] &&
           (*limit_cut)[1]==(*empty_cut)[1] &&
           (*limit_cut)[2]>(*empty_cut)[2]);
    auto invalid=intent;
    invalid.limit_price_ticks=-1;
    assert(risk.admit(99,invalid).status==
           risk::AdmissionStatusV1::Invalid);
    const auto admitted=risk.admit(1,intent);
    assert(admitted.status==risk::AdmissionStatusV1::Accepted);
    assert(admitted.admission && admitted.admission->token);
    assert(risk.bind_route(admitted.admission->token,901,1,801));
    assert(risk.reserved_lots({1,10,99})==4);
    auto rejected_intent=intent;
    rejected_intent.intent_id=101;
    rejected_intent.open_quantity_lots=2;
    assert(risk.admit(2,rejected_intent).status==
           risk::AdmissionStatusV1::LimitExceeded);
    execution::ExecutionIngressJournal ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(ingress.healthy());
    assert(risk.consume_fill(admitted.admission->token,fill,ingress)==
           risk::ConsumeStatusV1::UnconfirmedFact);
    assert(ingress.append(fill).ack==execution::AckLevel::BusinessApplied);
    assert(risk.consume_fill(admitted.admission->token,fill,ingress)==
           risk::ConsumeStatusV1::Applied);
    assert(risk.reserved_lots({1,10,99})==0);
    const auto final_cut=risk.journal_position();
    assert(final_cut && (*final_cut)[2]>(*limit_cut)[2]);
    const auto moved=dir/"moved-risk.grk";
    std::filesystem::rename(risk_path,moved);
    std::filesystem::copy_file(moved,risk_path);
    assert(!risk.journal_position());
    std::filesystem::remove(risk_path);
    std::filesystem::rename(moved,risk_path);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest && registry.healthy());
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    assert(risk.healthy() && risk.reserved_lots({1,10,99})==0);
    const auto replay=risk.admit(1,intent);
    assert(replay.status==risk::AdmissionStatusV1::Replay);
    assert(replay.admission && replay.admission->token==1);
    assert(!risk.bind_route(1,901,1,801));
    auto rejected_intent=intent;
    rejected_intent.intent_id=101;
    rejected_intent.open_quantity_lots=2;
    assert(risk.admit(2,rejected_intent).status==
           risk::AdmissionStatusV1::LimitExceeded);
  }
  for (int size=1;size<=3;++size) {
    {
      std::ofstream tail(risk_path,std::ios::binary|std::ios::app);
      tail.write("GRK",size);
    }
    {
      execution_flow::DurableIngressSourceRegistry registry(
          registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
      const auto manifest=execution_flow::DurableSourceManifestV1::recover(
          manifest_path);
      assert(manifest);
      risk::DurableQuantityRiskLedgerV1 recovered(risk_path,*manifest,registry,
          risk::RiskJournalOpenModeV1::RecoverExisting);
      assert(!recovered.healthy() &&
             recovered.status()==risk::RiskJournalStatusV1::Corrupt);
    }
    std::filesystem::resize_file(risk_path,
        std::filesystem::file_size(risk_path)-size);
  }
  {
    const auto old=dir/"old-fills.gtw";
    std::filesystem::rename(ingress_path,old);
    std::filesystem::copy_file(old,ingress_path);
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 rejected(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    assert(!rejected.healthy());
    assert(rejected.status()==risk::RiskJournalStatusV1::SourceUnavailable);
    std::filesystem::remove(ingress_path);
    std::filesystem::rename(old,ingress_path);
  }
  {
    const int fd=::open(risk_path.c_str(),O_RDWR);
    assert(fd>=0);
    char changed{};
    assert(::pread(fd,&changed,1,20)==1);
    changed^=1;
    assert(::pwrite(fd,&changed,1,20)==1);
    assert(::fsync(fd)==0);
    ::close(fd);
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 corrupt(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    assert(!corrupt.healthy());
    assert(corrupt.status()==risk::RiskJournalStatusV1::Corrupt);
  }
  std::filesystem::remove_all(dir);
}

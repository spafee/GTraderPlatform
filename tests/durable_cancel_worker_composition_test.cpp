#include <gtrader/execution_projection/durable_cancel_verifier_factory_v1.hpp>
#include <gtrader/execution/async_ingress_worker_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <filesystem>
#include <unistd.h>

using namespace gtrader;

int main() {
  char name[]="/tmp/gtrader-cancel-worker-composition-XXXXXX";
  assert(::mkdtemp(name));
  const std::filesystem::path dir(name);
  const auto ingress_path=dir/"ingress.gtw";
  const auto sibling_path=dir/"sibling.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto risk_path=dir/"risk.grk";
  const auto oms_path=dir/"orders.omj";
  const auto wrong_oms_path=dir/"wrong-orders.omj";
  const execution::IngressStreamV1 stream{1,94,11,46};
  const execution::IngressStreamV1 sibling_stream{1,95,11,46};
  const contracts::ExecutionIntentV1 intent{
      100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
  const contracts::ExternalCancelConfirmedV1 cancel{
      {901,1,11,94,1,301,1001,1},7,5001,8001,12,
      10,701,1,711,99,contracts::Side::Buy,4};
  execution::IngressFileIdentityV1 ingress_file{};
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    execution::ExecutionIngressJournal sibling(sibling_path,sibling_stream);
    assert(ingress.healthy() && registry.register_source(ingress));
    assert(sibling.healthy() && registry.register_source(sibling));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream,sibling_stream}));
    ingress_file=*ingress.file_identity();
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest && manifest->matches(registry));
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting,
        ingress_file);
    assert(ingress.healthy() && risk.healthy() && oms.healthy());
    assert(risk.set_limit({1,10,99},5));
    const auto admission=risk.admit(1,intent);
    assert(admission.admission && admission.admission->token==1);
    assert(risk.bind_route(1,701,1,711));
    assert(oms.add({1,701,1,10,7,99,4,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(11,1,701,1,711,4)==oms::Status::Ok);
    assert(oms.request_cancel_external(12,1,711)==oms::Status::Ok);
    assert(ingress.append_cancel_confirmed(cancel).ack==
           execution::AckLevel::BusinessApplied);
    assert(risk.register_cancel(1,13,cancel,oms,ingress));
    assert(oms.confirm_cancel_external_v2(13,cancel)==oms::Status::Ok);
    assert(risk.transfer_cancel(1,cancel,ingress)==
           risk::CancelStatusV1::Applied);
    assert(risk.verified_cancel_binding(cancel,oms,ingress,stream,
        ingress_file,*ingress.validated_classified_prefix_cut(1)));
    oms::DurableReservationLedger wrong_oms(wrong_oms_path);
    assert(wrong_oms.healthy());
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(manifest && manifest->matches(registry));
  {
    execution::AsyncIngressWorkerHooksV1 hooks;
    hooks.make_cancel_verifier=
        execution_projection::make_durable_cancel_verifier_factory_v1(
            *manifest,registry,risk_path,oms_path);
    execution::AsyncIngressWorkerV1 worker(
        ingress_path,stream,ingress_file,2,2,4,std::move(hooks));
    assert(worker.start()==execution::AsyncIngressStartStatusV1::Ready);
    assert(worker.recovered().size()==1 &&
           worker.recovered()[0].cancel==cancel &&
           worker.recovered_cut() &&
           worker.recovered_cut()->prefix.sequence==1);
    execution::ExecutionIngressJournal sibling(
        sibling_path,sibling_stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(sibling.healthy());
    assert(sibling.append_non_economic({1,1,11,95,1,0,0,1}).ack==
           execution::AckLevel::BusinessApplied);
    worker.stop();
  }
  {
    execution::AsyncIngressWorkerHooksV1 hooks;
    hooks.make_cancel_verifier=
        execution_projection::make_durable_cancel_verifier_factory_v1(
            *manifest,registry,risk_path,wrong_oms_path);
    execution::AsyncIngressWorkerV1 worker(
        ingress_path,stream,ingress_file,2,2,4,std::move(hooks));
    assert(worker.start()==
           execution::AsyncIngressStartStatusV1::UnsupportedSource);
  }
  std::filesystem::remove_all(dir);
}

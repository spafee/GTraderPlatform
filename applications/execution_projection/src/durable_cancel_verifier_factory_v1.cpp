#include <gtrader/execution_projection/durable_cancel_verifier_factory_v1.hpp>

#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>

#include <memory>
#include <thread>
#include <utility>

namespace gtrader::execution_projection {
namespace {
bool valid_path(const std::filesystem::path& path) {
  return path.is_absolute() && path.lexically_normal()==path &&
         !path.filename().empty();
}
}

execution::AsyncIngressCancelVerifierFactoryV1
make_durable_cancel_verifier_factory_v1(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    std::filesystem::path risk_path,std::filesystem::path oms_path) {
  return [&manifest,&registry,risk_path=std::move(risk_path),
          oms_path=std::move(oms_path)](
      execution::ExecutionIngressJournal& source)
      -> execution::AsyncIngressCancelVerifierV1 {
    if (!valid_path(risk_path) || !valid_path(oms_path) ||
        risk_path==oms_path || risk_path==source.path() ||
        oms_path==source.path() || risk_path==manifest.path() ||
        oms_path==manifest.path() || risk_path==registry.path() ||
        oms_path==registry.path() || !manifest.matches(registry) ||
        !source.healthy() || !source.path_identity_matches()) return {};
    for (const auto& registered:registry.sources())
      if (registered.path==risk_path || registered.path==oms_path) return {};

    std::vector<std::shared_ptr<execution::ExecutionIngressJournal>>
        other_sources;
    std::vector<const execution::ExecutionIngressJournal*> source_views;
    source_views.reserve(registry.sources().size());
    bool found_source=false;
    for (const auto& registered:registry.sources()) {
      if (registered.path==source.path()) {
        const auto identity=source.file_identity();
        const auto stream=source.stream();
        if (!identity || identity->device!=registered.device ||
            identity->inode!=registered.inode ||
            stream.tenant_id!=registered.stream.tenant_id ||
            stream.producer_id!=registered.stream.producer_id ||
            stream.partition_key!=registered.stream.partition_key ||
            stream.epoch!=registered.stream.epoch) return {};
        found_source=true;
        source_views.push_back(&source);
        continue;
      }
      auto opened=std::make_shared<execution::ExecutionIngressJournal>(
          registered.path,registered.stream,std::function<int(int)>{},
          execution::IngressOpenMode::RecoverExisting,
          std::optional<execution::IngressFileIdentityV1>{
              execution::IngressFileIdentityV1{registered.device,
                                               registered.inode}});
      if (!opened->healthy() || !opened->path_identity_matches()) return {};
      source_views.push_back(opened.get());
      other_sources.push_back(std::move(opened));
    }
    if (!found_source || source_views.size()!=manifest.required().size())
      return {};

    auto oms=std::make_shared<oms::DurableReservationLedger>(
        oms_path,oms::DurableReservationOpenMode::RecoverExisting);
    if (!oms->healthy()) return {};
    auto risk=std::make_shared<risk::DurableQuantityRiskLedgerV1>(
        risk_path,manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting,
        source_views);
    if (!risk->healthy()) return {};

    const auto worker_thread=std::this_thread::get_id();
    return [risk=std::move(risk),oms=std::move(oms),&source,worker_thread](
        const contracts::ExternalCancelConfirmedV1& fact,
        const execution::AsyncIngressSourceCutV1& cut) {
      if (std::this_thread::get_id()!=worker_thread) return false;
      return risk->verified_cancel_binding(fact,*oms,source,cut.stream,
                                           cut.file,cut.prefix).has_value();
    };
  };
}

} // namespace gtrader::execution_projection

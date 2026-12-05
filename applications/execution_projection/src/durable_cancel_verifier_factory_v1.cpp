#include <gtrader/execution_projection/durable_cancel_verifier_factory_v1.hpp>

#include <gtrader/execution/durable_correction_journal_v2.hpp>
#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <thread>
#include <tuple>
#include <utility>

namespace gtrader::execution_projection {
namespace {
bool valid_path(const std::filesystem::path& path) {
  return path.is_absolute() && path.lexically_normal()==path &&
         !path.filename().empty();
}

struct OpenedRecoveryEvidence {
  std::vector<std::unique_ptr<execution::ExecutionIngressJournal>> sources;
  std::vector<const execution::ExecutionIngressJournal*> source_views;
  std::unique_ptr<oms::DurableReservationLedger> oms;
  std::map<std::filesystem::path,
           std::unique_ptr<execution::DurableCorrectionJournalV2>> journals;
  std::vector<std::unique_ptr<execution_flow::DurableCorrectionRecoveryV2>>
      checkpoints;
  std::vector<risk::RiskCorrectionEvidenceV1> corrections;
  std::unique_ptr<risk::DurableQuantityRiskLedgerV1> risk;
};

auto stream_key(const execution::IngressStreamV1& stream) {
  return std::tuple{stream.tenant_id,stream.producer_id,
                    stream.partition_key,stream.epoch};
}

bool open_sources(OpenedRecoveryEvidence& opened,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution::ExecutionIngressJournal& source) {
  bool found=false;
  for (const auto& registered:registry.sources()) {
    const execution::IngressFileIdentityV1 expected{
        registered.device,registered.inode};
    if (registered.path==source.path()) {
      const auto file=source.file_identity();
      if (!file || file->device!=expected.device || file->inode!=expected.inode ||
          stream_key(source.stream())!=stream_key(registered.stream))
        return false;
      found=true;
      opened.source_views.push_back(&source);
      continue;
    }
    auto journal=std::make_unique<execution::ExecutionIngressJournal>(
        registered.path,registered.stream,std::function<int(int)>{},
        execution::IngressOpenMode::RecoverExisting,expected);
    if (!journal->healthy() || !journal->path_identity_matches()) return false;
    opened.source_views.push_back(journal.get());
    opened.sources.push_back(std::move(journal));
  }
  return found;
}

bool open_corrections(OpenedRecoveryEvidence& opened,
    const std::vector<DurableCorrectionRecoveryLocationV1>& corrections) {
  for (const auto& entry:corrections) {
    auto checkpoint=
        std::make_unique<execution_flow::DurableCorrectionRecoveryV2>(
            entry.checkpoint_path);
    if (!checkpoint->healthy() || !checkpoint->checkpointed()) return false;
    const auto expected_file=checkpoint->binding().correction_file;
    if (!expected_file.device || !expected_file.inode) return false;
    auto [journal,inserted]=opened.journals.try_emplace(entry.journal_path);
    if (inserted)
      journal->second=std::make_unique<execution::DurableCorrectionJournalV2>(
          entry.journal_path,execution::CorrectionJournalOpenModeV2::RecoverExisting,
          expected_file);
    if (!journal->second->matches_file_identity(expected_file)) return false;
    const auto& binding=checkpoint->binding();
    const auto& records=journal->second->records();
    if (std::none_of(records.begin(),records.end(),[&](const auto& event) {
          return event.target.tie()==binding.target.tie() &&
                 event.target_source_key.tie()==binding.original_source.tie() &&
                 event.source_key.tie()==binding.correction_source.tie() &&
                 event.correction_id==binding.correction_id;
        })) return false;
    const auto& key=binding.correction_source;
    const auto source=std::find_if(opened.source_views.begin(),
        opened.source_views.end(),[&](const auto* candidate) {
          return stream_key(candidate->stream())==
              std::tuple{key.tenant_id,key.producer_id,key.partition_key,key.epoch};
        });
    if (source==opened.source_views.end() ||
        std::any_of(opened.corrections.begin(),opened.corrections.end(),
            [&](const auto& evidence) {
              return evidence.recovery->binding().correction_source.tie()==key.tie();
            }))
      return false;
    opened.corrections.push_back(
        {*source,journal->second.get(),checkpoint.get(),opened.oms.get()});
    opened.checkpoints.push_back(std::move(checkpoint));
  }
  return true;
}
}

RecoveredEvidenceVerifiersFactoryV1 make_durable_recovery_verifiers_factory_v1(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    std::filesystem::path risk_path,std::filesystem::path oms_path,
    std::vector<DurableCorrectionRecoveryLocationV1> corrections) {
  auto factory=[&manifest,&registry,risk_path=std::move(risk_path),
          oms_path=std::move(oms_path),corrections=std::move(corrections)](
      const execution::ExecutionIngressJournal& source)
      -> std::optional<RecoveredEvidenceVerifiersV1> {
    if (runtime::HotPathIoScopeV1::active() || !manifest.matches(registry) ||
        !source.healthy() || !source.path_identity_matches())
      return std::nullopt;
    std::set<std::filesystem::path> protected_paths{manifest.path(),registry.path()};
    for (const auto& member:registry.sources()) protected_paths.insert(member.path);
    const auto add_path=[&](const auto& path) {
      return valid_path(path) && protected_paths.insert(path).second;
    };
    if (!add_path(risk_path) || !add_path(oms_path)) return std::nullopt;
    std::set<std::filesystem::path> journal_paths;
    for (const auto& entry:corrections) {
      if ((journal_paths.insert(entry.journal_path).second &&
           !add_path(entry.journal_path)) || !add_path(entry.checkpoint_path))
        return std::nullopt;
    }

    auto opened=std::make_shared<OpenedRecoveryEvidence>();
    if (!open_sources(*opened,registry,source)) return std::nullopt;
    opened->oms=std::make_unique<oms::DurableReservationLedger>(
        oms_path,oms::DurableReservationOpenMode::RecoverExisting);
    if (!opened->oms->healthy() || !open_corrections(*opened,corrections))
      return std::nullopt;
    opened->risk=std::make_unique<risk::DurableQuantityRiskLedgerV1>(
        risk_path,manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting,
        opened->source_views,opened->corrections);
    if (!opened->risk->healthy()) return std::nullopt;
    if (!corrections.empty()) {
      const auto applied=opened->risk->applied_corrections_snapshot();
      if (!applied || applied->size()!=opened->corrections.size())
        return std::nullopt;
    }

    // Risk has reconstructed the durable records. Release sibling Ingress
    // writer locks before returning so their owners can resume independently.
    std::erase_if(opened->corrections,[&](const auto& evidence) {
      return evidence.correction_ingress!=&source;
    });
    std::erase_if(opened->checkpoints,[&](const auto& checkpoint) {
      return std::none_of(opened->corrections.begin(),opened->corrections.end(),
          [&](const auto& evidence) { return evidence.recovery==checkpoint.get(); });
    });
    std::erase_if(opened->journals,[&](const auto& journal) {
      return std::none_of(opened->corrections.begin(),opened->corrections.end(),
          [&](const auto& evidence) { return evidence.corrections==journal.second.get(); });
    });
    opened->source_views.clear();
    opened->sources.clear();

    const auto worker=std::this_thread::get_id();
    return RecoveredEvidenceVerifiersV1{
        [opened,&source,worker](const contracts::ExternalCancelConfirmedV1& fact,
                                const execution::AsyncIngressSourceCutV1& cut) {
          return std::this_thread::get_id()==worker &&
              opened->risk->verified_cancel_binding(
                  fact,*opened->oms,source,cut.stream,cut.file,cut.prefix).has_value();
        },
        [opened,&source,worker](const execution::ExecutionCorrectionV2& event)
            -> std::optional<risk::VerifiedRiskCorrectionBindingV1> {
          if (std::this_thread::get_id()!=worker) return std::nullopt;
          const auto evidence=std::find_if(
              opened->corrections.begin(),opened->corrections.end(),
              [&](const auto& item) {
                return item.correction_ingress==&source &&
                    item.recovery->binding().correction_source.tie()==event.source_key.tie();
              });
          if (evidence==opened->corrections.end()) return std::nullopt;
          return opened->risk->verified_correction_binding(event,*evidence);
        }};
  };
  return RecoveredEvidenceVerifiersFactoryV1(std::move(factory),true);
}

execution::AsyncIngressCancelVerifierFactoryV1
make_durable_cancel_verifier_factory_v1(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    std::filesystem::path risk_path,std::filesystem::path oms_path) {
  return [factory=make_durable_recovery_verifiers_factory_v1(
              manifest,registry,std::move(risk_path),std::move(oms_path),{})](
      execution::ExecutionIngressJournal& source)
      -> execution::AsyncIngressCancelVerifierV1 {
    auto verifiers=factory(source);
    return verifiers ? std::move(verifiers->cancel) :
                       execution::AsyncIngressCancelVerifierV1{};
  };
}

} // namespace gtrader::execution_projection

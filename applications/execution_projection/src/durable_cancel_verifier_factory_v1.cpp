#include <gtrader/execution_projection/durable_cancel_verifier_factory_v1.hpp>

#include <gtrader/execution/durable_correction_journal_v2.hpp>
#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/risk/external_correction_reconciler_v1.hpp>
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
    if (!checkpoint->healthy() || (!checkpoint->checkpointed() && !entry.resume))
      return false;
    const auto expected_file=checkpoint->binding().correction_file;
    if (!expected_file.device || !expected_file.inode) return false;
    auto [journal,inserted]=opened.journals.try_emplace(entry.journal_path);
    if (inserted)
      journal->second=std::make_unique<execution::DurableCorrectionJournalV2>(
          entry.journal_path,entry.resume ?
              execution::CorrectionJournalOpenModeV2::RecoverPrepared :
              execution::CorrectionJournalOpenModeV2::RecoverExisting,
          expected_file);
    if (!journal->second->matches_file_identity(expected_file)) return false;
    const auto& binding=checkpoint->binding();
    const auto& records=journal->second->records();
    if (checkpoint->checkpointed() &&
        std::none_of(records.begin(),records.end(),[&](const auto& event) {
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

enum class CorrectionStartupState { Unavailable, Prepared, Applied };

CorrectionStartupState resume_correction(OpenedRecoveryEvidence& opened,
    execution::ExecutionIngressJournal& active,
    const DurableCorrectionRecoveryLocationV1::ResumeAuthorization& auth,
    const risk::RiskCorrectionEvidenceV1& evidence,
    execution::DurableCorrectionJournalV2& journal,
    execution_flow::DurableCorrectionRecoveryV2& checkpoint,
    const auto& verify_route) {
  const auto& event=auth.event;
  const auto& binding=checkpoint.binding();
  using Status=CorrectionStartupState;
  if (!auth.risk_token || !auth.oms_command_id ||
      evidence.correction_ingress!=&active || !verify_route ||
      binding.oms_command_id!=auth.oms_command_id ||
      binding.correction_id!=event.correction_id ||
      binding.target.tie()!=event.target.tie() ||
      binding.original_source.tie()!=event.target_source_key.tie() ||
      binding.correction_source.tie()!=event.source_key.tie())
    return Status::Unavailable;
  bool found=false;
  for (const auto* source:opened.source_views) {
    if (source->gap_state() || source->quarantined_report())
      return Status::Unavailable;
    for (const auto& raw:source->raw_corrections()) {
      if (source==&active && raw.tie()==event.tie()) {
        found=true;
      } else if (!source->validated_classification_cut(raw)) {
        return Status::Unavailable;
      }
    }
  }
  if (!found) {
    const auto& records=journal.records();
    const bool logical_record_seen=std::any_of(records.begin(),records.end(),
        [&](const auto& record) {
          return record.source_key.tie()==event.source_key.tie() ||
              record.target.tie()==event.target.tie();
        });
    return !checkpoint.checkpointed() && !logical_record_seen
        ? Status::Prepared : Status::Unavailable;
  }
  if (active.validated_classification_cut(event)) {
    const auto proof=opened.risk->verified_correction_binding(event,evidence);
    return proof && proof->risk_token==auth.risk_token &&
        proof->oms_command_id==auth.oms_command_id
        ? Status::Applied : Status::Unavailable;
  }
  const auto& key=event.target_source_key;
  const auto source=std::find_if(opened.source_views.begin(),
      opened.source_views.end(),[&](const auto* candidate) {
        return stream_key(candidate->stream())==
            std::tuple{key.tenant_id,key.producer_id,key.partition_key,key.epoch};
      });
  if (source==opened.source_views.end()) return Status::Unavailable;
  const auto original=(*source)->ledger().find(
      {key.tenant_id,key.producer_id,key.partition_key,key.event_id});
  if (!original) return Status::Unavailable;
  const auto route=verify_route(*original,**source);
  if (!route || route->risk_token!=auth.risk_token || !route->reservation_id ||
      !opened.risk->correction_eligible(auth.risk_token,*original,event,
          auth.oms_command_id,*opened.oms,**source,route->reservation_id))
    return Status::Unavailable;
  const auto status=risk::ExternalCorrectionReconcilerV1::resume_verified(
      *opened.risk,*opened.oms,**source,active,journal,checkpoint,
      auth.risk_token,*original,event);
  return status==risk::CorrectionReconcileStatusV1::Applied ||
      status==risk::CorrectionReconcileStatusV1::Replay
      ? Status::Applied : Status::Unavailable;
}
}

RecoveredEvidenceVerifiersFactoryV1 make_durable_recovery_verifiers_factory_v1(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    std::filesystem::path risk_path,std::filesystem::path oms_path,
    std::vector<DurableCorrectionRecoveryLocationV1> corrections) {
  const bool can_resume=std::any_of(corrections.begin(),corrections.end(),
      [](const auto& entry) { return entry.resume.has_value(); });
  auto factory=[&manifest,&registry,risk_path=std::move(risk_path),
          oms_path=std::move(oms_path),corrections=std::move(corrections)](
      execution::ExecutionIngressJournal& source,
      const RecoveredEvidenceVerifiersFactoryV1::ResumeRouteCheck& verify_route)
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
    std::optional<std::size_t> resume_index;
    for (std::size_t index=0;index<corrections.size();++index) {
      const auto& entry=corrections[index];
      if ((journal_paths.insert(entry.journal_path).second &&
           !add_path(entry.journal_path)) || !add_path(entry.checkpoint_path))
        return std::nullopt;
      if (entry.resume) {
        if (!verify_route || resume_index) return std::nullopt;
        resume_index=index;
      }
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
    bool prepared=false;
    if (resume_index) {
      const auto index=*resume_index;
      const auto& entry=corrections[index];
      const auto startup=resume_correction(*opened,source,*entry.resume,
          opened->corrections[index],*opened->journals.at(entry.journal_path),
          *opened->checkpoints[index],verify_route);
      if (startup==CorrectionStartupState::Unavailable) return std::nullopt;
      prepared=startup==CorrectionStartupState::Prepared;
    }
    if (!corrections.empty()) {
      const auto applied=opened->risk->applied_corrections_snapshot();
      if (!applied || applied->size()!=opened->corrections.size()-(prepared ? 1 : 0))
        return std::nullopt;
    }

    decltype(RecoveredEvidenceVerifiersV1::apply_correction) apply;
    if (resume_index) {
      const auto index=*resume_index;
      const auto& entry=corrections[index];
      auto* journal=opened->journals.at(entry.journal_path).get();
      auto* checkpoint=opened->checkpoints[index].get();
      const auto authorization=*entry.resume;
      apply=[opened,&source,journal,checkpoint,authorization](
          const execution::ExecutionCorrectionV2& event,
          const trading_sim::BoundTradeV1& route)
          -> std::optional<risk::VerifiedRiskCorrectionBindingV1> {
        if (event.tie()!=authorization.event.tie() ||
            route.source_key.tie()!=event.target_source_key.tie() ||
            route.risk_token!=authorization.risk_token || !route.reservation_id ||
            !opened->risk->correction_eligible(route.risk_token,route.report,event,
                authorization.oms_command_id,*opened->oms,source,
                route.reservation_id)) return std::nullopt;
        if (!source.validated_raw_correction_cut(event)) {
          const auto logical=journal->journal_position();
          if (!checkpoint->validated_journal_fingerprint() || checkpoint->checkpointed() ||
              !journal->matches_file_identity(checkpoint->binding().correction_file) ||
              !logical || !journal->records().empty() || (*logical)[2]!=0 ||
              source.commit_raw_correction(event).ack!=execution::AckLevel::DurableCommitted)
            return std::nullopt;
        }
        const auto result=risk::ExternalCorrectionReconcilerV1::resume_verified(
            *opened->risk,*opened->oms,source,source,*journal,*checkpoint,
            route.risk_token,route.report,event);
        if (result!=risk::CorrectionReconcileStatusV1::Applied &&
            result!=risk::CorrectionReconcileStatusV1::Replay) return std::nullopt;
        return opened->risk->verified_correction_binding(
            event,{&source,journal,checkpoint,opened->oms.get()});
      };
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
        },std::move(apply)};
  };
  return RecoveredEvidenceVerifiersFactoryV1(std::move(factory),true,can_resume);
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

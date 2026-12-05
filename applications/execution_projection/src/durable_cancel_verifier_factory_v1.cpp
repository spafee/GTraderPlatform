#include <gtrader/execution_projection/durable_cancel_verifier_factory_v1.hpp>

#include <gtrader/execution/durable_correction_journal_v2.hpp>
#include <gtrader/execution_flow/durable_correction_recovery_v2.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/risk/external_correction_reconciler_v1.hpp>
#include <gtrader/risk/external_fill_reconciler_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <thread>
#include <tuple>
#include <utility>

namespace gtrader::risk {
class GroupedRecoveryCorrectionAccessV1 {
public:
  static CorrectionReconcileStatusV1 resume(
      DurableQuantityRiskLedgerV1& risk,oms::DurableReservationLedger& oms,
      const execution::ExecutionIngressJournal& original_ingress,
      execution::ExecutionIngressJournal& correction_ingress,
      execution::DurableCorrectionJournalV2& corrections,
      execution_flow::DurableCorrectionRecoveryV2& recovery,
      std::uint64_t token,const execution::TradeReportV1& original,
      const execution::ExecutionCorrectionV2& event) {
    // The ordered recovery caller checks global consistency after the suffix.
    return ExternalCorrectionReconcilerV1::resume_impl(
        risk,oms,original_ingress,correction_ingress,corrections,
        recovery,token,original,event,false);
  }
};
}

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
  std::set<execution::ExecutionTargetKeyV2> targets;
  std::set<std::tuple<std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t>> ids;
  std::set<std::uint64_t> commands;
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
    const auto& target=binding.target;
    if (!targets.insert(target).second ||
        !ids.emplace(target.tenant_id,target.venue_id,target.venue_session_id,
                     binding.correction_id).second ||
        !commands.insert(binding.oms_command_id).second)
      return false;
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

std::optional<bool> authorized_cancel_command_state(
    OpenedRecoveryEvidence& opened,const execution::ExecutionIngressJournal& source,
    const DurableCancelAuthorizationV1& authorization) {
  const auto& fact=authorization.fact;
  const auto tenant=fact.envelope.tenant_id;
  const auto command=authorization.oms_command_id;
  const auto oms_cut=opened.oms->validated_journal_cut();
  const auto used=opened.oms->command_id_used(tenant,command);
  const auto registered=opened.risk->cancel_registration_matches(
      authorization.risk_token,command,fact,source);
  if (!oms_cut || !used || !registered) return std::nullopt;
  if (*used) {
    if (!*registered || !opened.oms->command_matches_external_cancel(command,fact))
      return std::nullopt;
  } else {
    const auto hold=opened.oms->snapshot_hold(tenant,fact.reservation_id);
    const auto order=opened.oms->snapshot(tenant,fact.order_id);
    if (!hold || hold->route!=oms::Route::External || !hold->cancel_pending ||
        hold->cancel_request_id!=fact.cancel_request_id || hold->lots!=fact.cancelled_lots ||
        hold->order!=fact.order_id || hold->revision!=fact.order_revision ||
        !order || order->order.revision!=fact.order_revision ||
        order->order.account!=fact.account_id || order->order.venue!=fact.venue_id ||
        order->order.instrument!=fact.instrument_id || order->order.side!=fact.side)
      return std::nullopt;
  }
  return opened.oms->validated_journal_cut()==oms_cut ? used : std::nullopt;
}

bool reconcile_authorized_cancel(OpenedRecoveryEvidence& opened,
    const execution::ExecutionIngressJournal& source,
    const contracts::ExternalCancelConfirmedV1& fact,
    const execution::AsyncIngressSourceCutV1& cut,
    const std::vector<DurableCancelAuthorizationV1>& cancels,
    bool historical_recovery=false) {
  const auto authorization=std::find_if(cancels.begin(),cancels.end(),
      [&](const auto& entry) {
        return entry.fact.envelope.event_id==fact.envelope.event_id ||
            entry.fact.envelope.producer_sequence==fact.envelope.producer_sequence;
      });
  if (authorization!=cancels.end() && authorization->fact!=fact) return false;
  const auto verify_binding=[&] {
    return historical_recovery
        ? opened.risk->verified_cancel_at_classified_cut(
            fact,*opened.oms,source,cut.stream,cut.file,cut.prefix)
        : opened.risk->verified_cancel_binding(
            fact,*opened.oms,source,cut.stream,cut.file,cut.prefix);
  };
  if (authorization==cancels.end()) return verify_binding().has_value();
  if (const auto proof=verify_binding()) {
    return proof->token==authorization->risk_token &&
        proof->oms_command_id==authorization->oms_command_id;
  }
  const auto file=source.file_identity();
  const auto first=source.validated_first_complete_prefix_covering(
      fact.envelope.producer_sequence);
  if (!file || !first || first->sequence!=cut.prefix.sequence ||
      first->byte_size!=cut.prefix.byte_size || first->crc32!=cut.prefix.crc32 ||
      file->device!=cut.file.device || file->inode!=cut.file.inode ||
      stream_key(cut.stream)!=stream_key(source.stream()) ||
      source.stream().epoch!=authorization->source_epoch)
    return false;

  const auto command=authorization->oms_command_id;
  const auto used=authorized_cancel_command_state(opened,source,*authorization);
  if (!used ||
      !opened.risk->register_cancel(authorization->risk_token,command,fact,*opened.oms,source))
    return false;
  if (!*used && opened.oms->confirm_cancel_external_v2(command,fact)!=oms::Status::Ok)
    return false;
  const auto confirmed_cut=opened.oms->validated_journal_cut();
  if (!confirmed_cut || !opened.oms->command_matches_external_cancel(command,fact) ||
      opened.oms->validated_journal_cut()!=confirmed_cut)
    return false;
  const auto applied=opened.risk->transfer_cancel(authorization->risk_token,fact,source);
  if (applied!=risk::CancelStatusV1::Applied && applied!=risk::CancelStatusV1::Replay)
    return false;
  const auto proof=verify_binding();
  return proof && proof->token==authorization->risk_token &&
      proof->oms_command_id==authorization->oms_command_id;
}

bool matches_fill(const DurableFillAuthorizationV1& expected,
                  const execution::TradeReportV1& report) {
  const auto& envelope=report.envelope;
  return expected.source.tenant_id==envelope.tenant_id &&
      expected.source.producer_id==envelope.producer_id &&
      expected.source.partition_key==envelope.partition_key &&
      expected.source.event_id==envelope.event_id &&
      expected.producer_sequence==envelope.producer_sequence &&
      expected.plan_id==envelope.correlation_id &&
      expected.venue_id==report.venue_id &&
      expected.venue_session_id==report.venue_session_id &&
      expected.execution_id==report.execution_id;
}

bool apply_authorized_fill(OpenedRecoveryEvidence& opened,
    const execution::ExecutionIngressJournal& source,
    const DurableFillAuthorizationV1& authorization,
    const trading_sim::BoundTradeV1& route,bool grouped_recovery=false) {
  if (route.source_key.tie()!=authorization.source.tie() ||
      route.route_plan_id!=authorization.plan_id ||
      route.expected_venue_session_id!=authorization.venue_session_id ||
      !matches_fill(authorization,route.report)) return false;
  const auto status=risk::ExternalFillReconcilerV1::apply(
      *opened.risk,*opened.oms,source,route.risk_token,route.reservation_id,
      authorization.oms_command_id,route.report);
  return status==risk::FillReconcileStatusV1::Applied ||
         status==risk::FillReconcileStatusV1::Replay ||
         (grouped_recovery && status==risk::FillReconcileStatusV1::Divergent);
}

bool verifies_fill(OpenedRecoveryEvidence& opened,
    const execution::ExecutionIngressJournal& source,
    const DurableFillAuthorizationV1& authorization,
    const trading_sim::BoundTradeV1& route,bool historical_recovery=false) {
  if (route.source_key.tie()!=authorization.source.tie() ||
      route.route_plan_id!=authorization.plan_id ||
      route.expected_venue_session_id!=authorization.venue_session_id ||
      !matches_fill(authorization,route.report)) return false;
  const auto& report=route.report;
  const auto tenant=report.envelope.tenant_id;
  const auto risk_cut=opened.risk->journal_position();
  const auto oms_cut=opened.oms->validated_journal_cut();
  const auto verify_risk=[&] {
    if (historical_recovery)
      return opened.risk->verified_fill_at_classified_cut(
          route.risk_token,route.reservation_id,authorization.oms_command_id,report,source);
    return opened.risk->route_matches(route.risk_token,report.order_id,
               report.order_revision,route.reservation_id) &&
        opened.risk->verified_fill_binding(route.risk_token,authorization.oms_command_id,
            report,source);
  };
  return risk_cut && oms_cut && verify_risk() &&
      opened.oms->command_matches_external_fill(tenant,authorization.oms_command_id,
          report.venue_id,report.venue_session_id,route.reservation_id,
          report.execution_id,report.quantity_lots)==true &&
      opened.oms->external_fill_order_match(tenant,report.venue_id,
          report.venue_session_id,report.execution_id,report.order_id,
          report.order_revision,report.account_id,report.instrument_id,report.side)==true &&
      opened.risk->journal_position()==risk_cut &&
      opened.oms->validated_journal_cut()==oms_cut;
}

enum class CorrectionStartupState { Unavailable, Prepared, Pending, Applied };

CorrectionStartupState resume_correction(OpenedRecoveryEvidence& opened,
    execution::ExecutionIngressJournal& active,
    const DurableCorrectionRecoveryLocationV1::ResumeAuthorization& auth,
    const risk::RiskCorrectionEvidenceV1& evidence,
    execution::DurableCorrectionJournalV2& journal,
    execution_flow::DurableCorrectionRecoveryV2& checkpoint,
    const auto& verify_route,bool commit) {
  const auto& event=auth.event;
  const auto& binding=checkpoint.binding();
  using Status=CorrectionStartupState;
  if (!execution::ExecutionCorrectionLedgerV2::valid_event(event) ||
      event.predecessor_revision!=0 || event.revision!=1 ||
      !auth.risk_token || !auth.oms_command_id ||
      evidence.correction_ingress!=&active || !verify_route ||
      binding.oms_command_id!=auth.oms_command_id ||
      binding.correction_id!=event.correction_id ||
      binding.target.tie()!=event.target.tie() ||
      binding.original_source.tie()!=event.target_source_key.tie() ||
      binding.correction_source.tie()!=event.source_key.tie())
    return Status::Unavailable;
  const auto& raw=active.raw_corrections();
  const auto recorded=std::find_if(raw.begin(),raw.end(),[&](const auto& candidate) {
    return candidate.source_key.tie()==event.source_key.tie();
  });
  if (recorded!=raw.end() && recorded->tie()!=event.tie())
    return Status::Unavailable;
  const bool found=recorded!=raw.end();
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
  if (active.validated_classification_cut(event)) {
    if (!commit) return Status::Applied;
    const auto proof=opened.risk->verified_correction_binding(event,evidence);
    return proof && proof->risk_token==auth.risk_token &&
        proof->oms_command_id==auth.oms_command_id
        ? Status::Applied : Status::Unavailable;
  }
  if (!commit) return Status::Pending;
  for (const auto& cancel:active.cancel_facts_snapshot()) {
    if (cancel.envelope.producer_sequence>=event.producer_sequence) continue;
    const auto file=active.file_identity();
    const auto cut=active.validated_first_complete_prefix_covering(
        cancel.envelope.producer_sequence);
    if (!file || !cut || cut->sequence>=event.producer_sequence ||
        !opened.risk->verified_cancel_at_classified_cut(
            cancel,*opened.oms,active,active.stream(),*file,*cut))
      return Status::Unavailable;
  }
  const auto status=risk::GroupedRecoveryCorrectionAccessV1::resume(
      *opened.risk,*opened.oms,**source,active,journal,checkpoint,
      auth.risk_token,*original,event);
  return status==risk::CorrectionReconcileStatusV1::Applied ||
      status==risk::CorrectionReconcileStatusV1::Replay
      ? Status::Applied : Status::Unavailable;
}
}

RecoveredEvidenceVerifiersFactoryV1 RecoveredEvidenceVerifiersFactoryV1::build(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    std::filesystem::path risk_path,std::filesystem::path oms_path,
    std::vector<DurableCorrectionRecoveryLocationV1> corrections,
    std::vector<DurableFillAuthorizationV1> fills,
    std::vector<DurableCancelAuthorizationV1> cancels,bool grouped_recovery) {
  std::function<bool(const trading_sim::Grc2FillIntentV1&)> matches_fill_intent;
  if (!fills.empty())
    matches_fill_intent=[fills](const trading_sim::Grc2FillIntentV1& intent) {
      return std::any_of(fills.begin(),fills.end(),[&](const auto& fill) {
        return fill.producer_sequence==intent.sequence &&
            fill.source.event_id==intent.event_id &&
            fill.oms_command_id==intent.oms_command_id;
      });
    };
  const bool can_resume=(grouped_recovery && !cancels.empty()) ||
      std::any_of(corrections.begin(),corrections.end(),
      [](const auto& entry) { return entry.resume.has_value(); });
  auto factory=[&manifest,&registry,risk_path=std::move(risk_path),
          oms_path=std::move(oms_path),corrections=std::move(corrections),
          fills=std::move(fills),cancels=std::move(cancels),grouped_recovery](
      execution::ExecutionIngressJournal& source,
      const RecoveredEvidenceVerifiersFactoryV1::ResumeRouteCheck& verify_route)
      -> std::optional<RecoveredEvidenceVerifiersV1> {
    if (runtime::HotPathIoScopeV1::active() || !manifest.matches(registry) ||
        !source.healthy() || !source.path_identity_matches())
      return std::nullopt;
    if (grouped_recovery && !cancels.empty() && !verify_route)
      return std::nullopt;
    std::set<std::filesystem::path> protected_paths{manifest.path(),registry.path()};
    for (const auto& member:registry.sources()) protected_paths.insert(member.path);
    const auto add_path=[&](const auto& path) {
      return valid_path(path) && protected_paths.insert(path).second;
    };
    if (!add_path(risk_path) || !add_path(oms_path)) return std::nullopt;
    std::set<std::filesystem::path> journal_paths;
    for (std::size_t index=0;index<corrections.size();++index) {
      const auto& entry=corrections[index];
      if ((journal_paths.insert(entry.journal_path).second &&
           !add_path(entry.journal_path)) || !add_path(entry.checkpoint_path))
        return std::nullopt;
      if (entry.resume && !verify_route) return std::nullopt;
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
    auto recovered_cancels=grouped_recovery ? source.cancel_events_snapshot() :
        decltype(source.cancel_events_snapshot()){};
    std::sort(recovered_cancels.begin(),recovered_cancels.end(),
              [](const auto& a,const auto& b) { return a.first<b.first; });
    std::set<std::uint64_t> cancel_events,cancel_sequences,cancel_commands;
    const auto& active_stream=source.stream();
    for (const auto& cancel:cancels) {
      const auto& envelope=cancel.fact.envelope;
      if (!cancel.fact.valid() || !cancel.risk_token || !cancel.oms_command_id ||
          cancel.source_epoch!=active_stream.epoch ||
          envelope.tenant_id!=active_stream.tenant_id ||
          envelope.producer_id!=active_stream.producer_id ||
          envelope.partition_key!=active_stream.partition_key ||
          !cancel_events.insert(envelope.event_id).second ||
          !cancel_sequences.insert(envelope.producer_sequence).second ||
          !cancel_commands.insert(cancel.oms_command_id).second) return std::nullopt;
      if (grouped_recovery &&
          (std::none_of(recovered_cancels.begin(),recovered_cancels.end(),
              [&](const auto& entry) { return entry.second==cancel.fact; }) ||
          std::any_of(opened->checkpoints.begin(),opened->checkpoints.end(),
              [&](const auto& checkpoint) {
                return checkpoint->binding().oms_command_id==cancel.oms_command_id;
              }))) return std::nullopt;
    }
    if (!fills.empty() && (!verify_route || source.quarantined_report() ||
                          source.unclassified_raw_report() || source.gap_state()))
      return std::nullopt;
    std::set<std::uint64_t> fill_events,fill_sequences,fill_commands;
    std::set<std::tuple<std::uint64_t,std::uint64_t,std::uint64_t>> fill_executions;
    struct RecoveryFill {
      const DurableFillAuthorizationV1* authorization;
      execution::TradeReportV1 report;
      std::optional<trading_sim::BoundTradeV1> route;
    };
    std::vector<RecoveryFill> recovered_fills;
    for (const auto& fill:fills) {
      const auto& key=fill.source;
      const auto& stream=source.stream();
      if (std::tuple{key.tenant_id,key.producer_id,key.partition_key,key.epoch}!=
              stream_key(stream) ||
          !key.event_id || !fill.producer_sequence || !fill.plan_id || !fill.venue_id ||
          !fill.venue_session_id || !fill.execution_id || !fill.oms_command_id ||
          cancel_events.contains(key.event_id) ||
          cancel_sequences.contains(fill.producer_sequence) ||
          cancel_commands.contains(fill.oms_command_id) ||
          !fill_events.insert(key.event_id).second ||
          !fill_sequences.insert(fill.producer_sequence).second ||
          !fill_commands.insert(fill.oms_command_id).second ||
          !fill_executions.emplace(fill.venue_id,fill.venue_session_id,fill.execution_id).second ||
          std::any_of(opened->checkpoints.begin(),opened->checkpoints.end(),
              [&](const auto& checkpoint) {
                return checkpoint->binding().oms_command_id==fill.oms_command_id;
              })) return std::nullopt;
      if (fill.producer_sequence>source.last_durable_sequence()) continue;
      const auto report=source.ledger().find(
          {key.tenant_id,key.producer_id,key.partition_key,key.event_id});
      if (!report || !matches_fill(fill,*report)) return std::nullopt;
      std::optional<trading_sim::BoundTradeV1> route;
      if (source.validated_first_complete_prefix_covering(fill.producer_sequence)) {
        route=verify_route(*report,source);
        if (!route) return std::nullopt;
      }
      recovered_fills.push_back({&fill,*report,std::move(route)});
    }
    struct AuthorizedCorrection {
      DurableCorrectionRecoveryLocationV1::ResumeAuthorization authorization;
      execution::DurableCorrectionJournalV2* journal;
      execution_flow::DurableCorrectionRecoveryV2* checkpoint;
    };
    std::vector<AuthorizedCorrection> authorized;
    std::size_t prepared=0;
    std::set<std::uint64_t> authorized_sequences;
    std::optional<std::size_t> pending;
    const auto resume=[&](std::size_t index,bool commit) {
      const auto& entry=corrections[index];
      return resume_correction(*opened,source,*entry.resume,
          opened->corrections[index],*opened->journals.at(entry.journal_path),
          *opened->checkpoints[index],verify_route,commit);
    };
    for (std::size_t index=0;index<corrections.size();++index) {
      const auto& entry=corrections[index];
      if (!entry.resume) continue;
      const auto& event=entry.resume->event;
      if (fill_sequences.contains(event.producer_sequence) ||
          fill_events.contains(event.source_key.event_id) ||
          cancel_sequences.contains(event.producer_sequence) ||
          cancel_events.contains(event.source_key.event_id) ||
          !authorized_sequences.insert(event.producer_sequence).second)
        return std::nullopt;
      switch (resume(index,false)) {
        case CorrectionStartupState::Unavailable: return std::nullopt;
        case CorrectionStartupState::Prepared: ++prepared; break;
        case CorrectionStartupState::Pending:
          if (pending) return std::nullopt;
          pending=index;
          break;
        case CorrectionStartupState::Applied: break;
      }
      authorized.push_back({*entry.resume,opened->journals.at(entry.journal_path).get(),
                            opened->checkpoints[index].get()});
    }
    const auto pending_sequence=pending ?
        std::optional{corrections[*pending].resume->event.producer_sequence} :
        std::nullopt;
    for (const auto& fill:recovered_fills)
      if (!fill.route && (!pending_sequence ||
                         fill.authorization->producer_sequence<=*pending_sequence))
        return std::nullopt;
    if (pending_sequence) {
      for (const auto& [sequence,fact]:recovered_cancels) {
        if (sequence<=*pending_sequence) continue;
        const auto auth=std::find_if(cancels.begin(),cancels.end(),
            [&](const auto& entry) { return entry.fact==fact; });
        if (auth==cancels.end()) {
          if (!opened->risk->durable_cancel_effect_matches(fact,*opened->oms,source))
            return std::nullopt;
          continue;
        }
        const auto used=opened->oms->command_id_used(
            fact.envelope.tenant_id,auth->oms_command_id);
        if (!used || (*used && !authorized_cancel_command_state(*opened,source,*auth)) ||
            !opened->risk->cancel_registration_matches(
                auth->risk_token,auth->oms_command_id,fact,source)) return std::nullopt;
      }
    }
    // Validate the recovery suffix before any authorized economic write.
    if (grouped_recovery &&
        (!authorized.empty() || !cancels.empty() || !recovered_fills.empty())) {
      for (const auto* member:opened->source_views) {
        if (member->gap_state() || member->quarantined_report() ||
            member->unclassified_raw_report()) return std::nullopt;
        for (const auto& raw:member->raw_corrections()) {
          if (!member->validated_classification_cut(raw) &&
              (member!=&source || !pending ||
               raw.tie()!=corrections[*pending].resume->event.tie()))
            return std::nullopt;
        }
      }
    }
    std::sort(recovered_fills.begin(),recovered_fills.end(),[](const auto& a,const auto& b) {
      return a.authorization->producer_sequence<b.authorization->producer_sequence;
    });
    auto fill_it=recovered_fills.cbegin();
    auto cancel_it=recovered_cancels.cbegin();
    const auto recover_before=[&](std::optional<std::uint64_t> limit) {
      for (;;) {
        const bool select_cancel=cancel_it!=recovered_cancels.cend() &&
            (fill_it==recovered_fills.cend() ||
             cancel_it->first<fill_it->authorization->producer_sequence);
        if (!select_cancel && fill_it==recovered_fills.cend()) return true;
        const auto sequence=select_cancel ? cancel_it->first :
            fill_it->authorization->producer_sequence;
        if (limit && sequence>=*limit) return true;
        if (select_cancel) {
          const auto file=source.file_identity();
          const auto cut=source.validated_first_complete_prefix_covering(sequence);
          if (!file || !cut || (limit && cut->sequence>=*limit) ||
              !reconcile_authorized_cancel(*opened,source,cancel_it->second,
                  {source.stream(),*file,*cut},cancels,true))
            return false;
          ++cancel_it;
        } else {
          const auto& fill=*fill_it++;
          const auto route=verify_route(fill.report,source);
          const auto& authorization=fill.authorization;
          if (!route) return false;
          if (verifies_fill(*opened,source,*authorization,*route,limit.has_value()))
            continue;
          if (limit || !apply_authorized_fill(*opened,source,*authorization,*route,true) ||
              !verifies_fill(*opened,source,*authorization,*route)) return false;
        }
      }
    };
    if (pending &&
        (!recover_before(pending_sequence) ||
         resume(*pending,true)!=CorrectionStartupState::Applied))
      return std::nullopt;
    if (!authorized.empty()) {
      for (std::size_t index=0;index<corrections.size();++index) {
        if (corrections[index].resume && index!=pending &&
            resume(index,true)==CorrectionStartupState::Unavailable)
          return std::nullopt;
      }
    }
    if (!corrections.empty()) {
      const auto applied=opened->risk->applied_corrections_snapshot();
      if (!applied || applied->size()!=opened->corrections.size()-prepared)
        return std::nullopt;
    }

    if (grouped_recovery && !recover_before(std::nullopt)) return std::nullopt;
    if (grouped_recovery && (pending || !cancels.empty() || !recovered_fills.empty()) &&
        !opened->risk->oms_consistent(*opened->oms)) return std::nullopt;

    decltype(RecoveredEvidenceVerifiersV1::apply_correction) apply;
    const auto worker=std::this_thread::get_id();
    if (!authorized.empty()) {
      apply=[opened,&source,worker,authorized=std::move(authorized)](
          const execution::ExecutionCorrectionV2& event,
          const trading_sim::BoundTradeV1& route)
          -> std::optional<risk::VerifiedRiskCorrectionBindingV1> {
        if (std::this_thread::get_id()!=worker) return std::nullopt;
        const auto selected=std::find_if(authorized.begin(),authorized.end(),
            [&](const auto& item) { return item.authorization.event.tie()==event.tie(); });
        if (selected==authorized.end()) return std::nullopt;
        const auto& [authorization,journal,checkpoint]=*selected;
        if (route.source_key.tie()!=event.target_source_key.tie() ||
            route.risk_token!=authorization.risk_token || !route.reservation_id ||
            !opened->risk->correction_eligible(route.risk_token,route.report,event,
                authorization.oms_command_id,*opened->oms,source,
                route.reservation_id)) return std::nullopt;
        if (!source.validated_raw_correction_cut(event)) {
          const auto logical=journal->journal_position();
          const auto& records=journal->records();
          const bool blocked=std::any_of(records.begin(),records.end(),
              [&](const auto& prior) {
                return prior.source_key.tie()==event.source_key.tie() ||
                    (prior.target.tie()==event.target.tie() &&
                     prior.revision==event.revision) ||
                    (prior.correction_id==event.correction_id &&
                     prior.tenant_id==event.tenant_id && prior.venue_id==event.venue_id &&
                     prior.target.venue_session_id==event.target.venue_session_id);
              });
          const bool valid_cut=logical && (records.empty() ? (*logical)[2]==0 :
              journal->validated_durable_cut(records.back(),*logical).has_value());
          if (!checkpoint->validated_journal_fingerprint() || checkpoint->checkpointed() ||
              !journal->matches_file_identity(checkpoint->binding().correction_file) ||
              !valid_cut || blocked ||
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

    decltype(RecoveredEvidenceVerifiersV1::prepare_fill) prepare_fill;
    decltype(RecoveredEvidenceVerifiersV1::apply_fill) apply_fill;
    decltype(RecoveredEvidenceVerifiersV1::verify_fill) verify_fill;
    if (!fills.empty()) {
      const auto find_fill=[worker,fills](const execution::TradeReportV1& report)
          -> const DurableFillAuthorizationV1* {
        if (std::this_thread::get_id()!=worker) return nullptr;
        const auto fill=std::find_if(fills.begin(),fills.end(),
            [&](const auto& item) { return matches_fill(item,report); });
        return fill==fills.end() ? nullptr : &*fill;
      };
      prepare_fill=[opened,find_fill](const trading_sim::BoundTradeV1& route)
          -> std::optional<trading_sim::Grc2FillIntentV1> {
        const auto* fill=find_fill(route.report);
        if (!fill || route.source_key.tie()!=fill->source.tie() ||
            !risk::ExternalFillReconcilerV1::eligible(*opened->risk,*opened->oms,
                route.risk_token,route.reservation_id,fill->oms_command_id,route.report))
          return std::nullopt;
        return trading_sim::Grc2FillIntentV1{
            fill->producer_sequence,fill->source.event_id,fill->oms_command_id};
      };
      apply_fill=[opened,&source,find_fill](const trading_sim::BoundTradeV1& route) {
        const auto* fill=find_fill(route.report);
        return fill && apply_authorized_fill(*opened,source,*fill,route);
      };
      verify_fill=[opened,&source,find_fill](const trading_sim::BoundTradeV1& route) {
        const auto* fill=find_fill(route.report);
        return fill && verifies_fill(*opened,source,*fill,route);
      };
    }
    return RecoveredEvidenceVerifiersV1{
        [opened,&source,worker,cancels,grouped_recovery](
            const contracts::ExternalCancelConfirmedV1& fact,
                                        const execution::AsyncIngressSourceCutV1& cut) {
          if (std::this_thread::get_id()!=worker) return false;
          if (!grouped_recovery)
            return reconcile_authorized_cancel(*opened,source,fact,cut,cancels);
          return opened->risk->verified_cancel_binding(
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
        },std::move(apply),
        [opened,worker](const risk::CorrectionJournalPrefixV1& prefix) {
          return std::this_thread::get_id()==worker &&
              opened->risk->validates_journal_prefix(prefix);
        },std::move(prepare_fill),std::move(apply_fill),std::move(verify_fill)};
  };
  return RecoveredEvidenceVerifiersFactoryV1(std::move(factory),true,can_resume,std::move(matches_fill_intent));
}

RecoveredEvidenceVerifiersFactoryV1 make_durable_recovery_verifiers_factory_v1(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    std::filesystem::path risk_path,std::filesystem::path oms_path,
    std::vector<DurableCorrectionRecoveryLocationV1> corrections,
    std::vector<DurableFillAuthorizationV1> fills,
    std::vector<DurableCancelAuthorizationV1> cancels) {
  return RecoveredEvidenceVerifiersFactoryV1::build(
      manifest,registry,std::move(risk_path),std::move(oms_path),
      std::move(corrections),std::move(fills),std::move(cancels),true);
}

execution::AsyncIngressCancelVerifierFactoryV1
make_durable_cancel_verifier_factory_v1(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    std::filesystem::path risk_path,std::filesystem::path oms_path,
    std::vector<DurableCancelAuthorizationV1> cancels) {
  return [factory=RecoveredEvidenceVerifiersFactoryV1::build(
              manifest,registry,std::move(risk_path),std::move(oms_path),{},{},
              std::move(cancels),false)](
      execution::ExecutionIngressJournal& source)
      -> execution::AsyncIngressCancelVerifierV1 {
    auto verifiers=factory(source);
    return verifiers ? std::move(verifiers->cancel) :
                       execution::AsyncIngressCancelVerifierV1{};
  };
}

} // namespace gtrader::execution_projection

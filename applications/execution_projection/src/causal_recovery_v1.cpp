#include <gtrader/execution_projection/causal_recovery_v1.hpp>
#include <gtrader/trading_sim/grc2_source_witness_v1.hpp>

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <tuple>
#include <vector>

namespace gtrader::execution_projection {
namespace {
bool same_stream(const execution::IngressStreamV1& a,
                 const execution::IngressStreamV1& b) noexcept {
  return std::tie(a.tenant_id,a.producer_id,a.partition_key,a.epoch)==
         std::tie(b.tenant_id,b.producer_id,b.partition_key,b.epoch);
}
bool matches_cut(const trading_sim::Grc2IngressCutV1& expected,
                 const execution::AsyncIngressSourceCutV1& actual) noexcept {
  return same_stream(expected.stream,actual.stream) &&
         expected.file.device==actual.file.device &&
         expected.file.inode==actual.file.inode &&
         expected.sequence==actual.prefix.sequence &&
         expected.byte_size==actual.prefix.byte_size &&
         expected.prefix_crc32==actual.prefix.crc32;
}
bool same_intent(const contracts::ExecutionIntentV1& a,
                 const contracts::ExecutionIntentV1& b) noexcept {
  return std::tie(a.intent_id,a.tenant_id,a.account_id,a.book_id,
                  a.venue_id,a.instrument_id,a.side,a.limit_price_ticks,
                  a.open_quantity_lots,a.risk_admission_token)==
         std::tie(b.intent_id,b.tenant_id,b.account_id,b.book_id,
                  b.venue_id,b.instrument_id,b.side,b.limit_price_ticks,
                  b.open_quantity_lots,b.risk_admission_token);
}
bool result_matches(const trading_sim::Grc2RecordV1& record,
                    const trading_sim::RiskOmsResultV1& result) noexcept {
  if (record.prepared_status==trading_sim::RiskOmsStatusV1::Ready)
    return result.status==trading_sim::RiskOmsStatusV1::Applied &&
           result.admission && result.hold &&
           result.admission->token==record.prospective_token &&
           result.admission->command_id==record.command.risk_command_id &&
           same_intent(result.admission->intent,record.command.intent) &&
           result.hold->order==record.command.order_id &&
           result.hold->revision==record.command.order_revision &&
           result.hold->lots==record.command.intent.open_quantity_lots &&
           result.hold->route==oms::Route::External &&
           !result.hold->peer && !result.hold->cancel_pending &&
           !result.hold->cancel_confirmed &&
           !result.hold->cancelled_lots &&
           !result.hold->cancel_request_id;
  return result.status==record.prepared_status && !result.admission &&
         !result.hold;
}
} // namespace

bool CausalRecoveryV1::seal_settlement_evidence(
    const trading_sim::Grc2IngressCutV1& cut,
    std::shared_ptr<const CausalCorrectionEvidenceV1> corrections) {
  if (!storage_.settlement_source_ || *storage_.settlement_source_!=cut)
    return false;

  using Scope=std::tuple<std::uint64_t,std::uint64_t,std::uint64_t>;
  constexpr auto maximum=std::numeric_limits<std::int64_t>::max();
  constexpr auto minimum=std::numeric_limits<std::int64_t>::min();
  const auto target=[](const execution::TradeReportV1& report) {
    return execution::ExecutionTargetKeyV2{report.envelope.tenant_id,
        report.venue_id,report.venue_session_id,report.execution_id};
  };
  execution::ExecutionCorrectionLedgerV2 ledger;
  std::map<execution::ExecutionTargetKeyV2,const execution::TradeReportV1*> originals;
  std::map<Scope,std::int64_t> totals;
  const auto adjust=[&](const execution::TradeReportV1& report,
                        std::uint64_t previous,std::uint64_t effective) {
    const bool increased=effective>=previous;
    const auto magnitude=increased ? effective-previous : previous-effective;
    if (magnitude>static_cast<std::uint64_t>(maximum)) return false;
    const auto lots=static_cast<std::int64_t>(magnitude);
    const auto delta=(report.side==contracts::Side::Buy)==increased ? lots : -lots;
    auto& total=totals[{report.envelope.tenant_id,report.account_id,report.instrument_id}];
    if ((delta>0 && total>maximum-delta) || (delta<0 && total<minimum-delta))
      return false;
    total+=delta;
    return true;
  };
  auto fill=storage_.settlement_fills_.begin();
  const auto end=storage_.settlement_fills_.end();
  const auto apply_fill=[&] {
    const auto& report=fill->report;
    const auto& envelope=report.envelope;
    const execution::SourceEventKeyV2 source{envelope.tenant_id,
        envelope.producer_id,envelope.partition_key,cut.stream.epoch,
        envelope.event_id};
    const auto key=target(report);
    if (ledger.append_original(key,report.quantity_lots,source)!=
            execution::CorrectionStatusV2::Applied ||
        !adjust(report,0,report.quantity_lots)) return false;
    originals.emplace(key,&report);
    ++fill;
    return true;
  };
  if (corrections) {
    for (const auto& proof:*corrections) {
      const auto& event=proof.event();
      while (fill!=end && fill->report.envelope.producer_sequence<event.producer_sequence)
        if (!apply_fill()) return false;
      const auto original=originals.find(event.target);
      const auto previous=ledger.effective_lots(event.target);
      if (original==originals.end() || !previous ||
          ledger.apply(event)!=execution::CorrectionStatusV2::Applied)
        return false;
      const auto effective=ledger.effective_lots(event.target);
      if (!effective || !adjust(*original->second,*previous,*effective)) return false;
    }
  }
  while (fill!=end)
    if (!apply_fill()) return false;
  CausalSettlementEvidenceBatchV1 batch;
  batch.positions_.reserve(totals.size());
  for (const auto& restored:state_.positions_) {
    if (!restored.used) continue;
    const auto observed=totals.find({restored.tenant,restored.account,restored.instrument});
    if (observed==totals.end() || observed->second!=restored.lots) return false;
    batch.positions_.push_back({restored.tenant,restored.account,restored.instrument,
                                restored.lots});
    totals.erase(observed);
  }
  if (!totals.empty()) return false;
  std::ranges::sort(batch.positions_,{},[](const auto& position) {
    return std::tie(position.tenant_id,position.account_id,position.instrument_id);
  });
  batch.binding_=binding_;
  batch.source_cut_=cut;
  batch.ingress_path_=storage_.config_.ingress_path;
  batch.grc2_path_=storage_.config_.grc2_path;
  batch.source_witness_path_=trading_sim::grc2_source_witness_path_v1(
      storage_.config_.grc1_path);
  batch.manifest_path_=manifest_.path();
  batch.registry_path_=registry_.path();
  batch.prefixes_.reserve(storage_.recovered_source_cuts_.size());
  for (const auto& source:storage_.recovered_source_cuts_) {
    if (batch.prefixes_.empty() || batch.prefixes_.back().sequence!=source.prefix.sequence)
      batch.prefixes_.push_back(source.prefix);
  }
  batch.fills_=std::move(storage_.settlement_fills_);
  batch.corrections_=std::move(corrections);
  settlement_evidence_=std::move(batch);
  return true;
}

CausalRecoveryStatusV1 CausalRecoveryV1::recover(
    CausalRecoveryCaptureV1 capture) noexcept {
  if (owner_!=std::this_thread::get_id())
    return CausalRecoveryStatusV1::WrongThread;
  if (attempted_) return CausalRecoveryStatusV1::AlreadyRun;
  attempted_=true;
  const auto abort=[this](CausalRecoveryStatusV1 status) noexcept {
    state_.valid_=false;
    storage_.stop();
    grc1_worker_.stop();
    return status;
  };
  try {
    const bool capture_settlement=capture==CausalRecoveryCaptureV1::SettlementEvidence;
    if (capture_settlement && !storage_.config_.route)
      return abort(CausalRecoveryStatusV1::RouteUnavailable);
    const auto& storage_binding=storage_.config_.binding;
    const auto& gate_binding=grc2_gate_.binding_;
    if (!trading_sim::valid_grc2_journal_binding(binding_) ||
        !(storage_binding.identity==binding_.identity) ||
        !(storage_binding.predecessor==binding_.predecessor) ||
        !(storage_binding.ingress_genesis==binding_.ingress_genesis) ||
        !(storage_binding.source_authority==binding_.source_authority) ||
        !(gate_binding.identity==binding_.identity) ||
        !(gate_binding.predecessor==binding_.predecessor) ||
        !(gate_binding.ingress_genesis==binding_.ingress_genesis) ||
        !(gate_binding.source_authority==binding_.source_authority) ||
        (storage_.config_.route &&
         storage_.config_.route->gro2_path!=outbox_path_) ||
        !grc1_worker_.configure_replay_only() ||
        grc1_worker_.start()!=trading_sim::Grc1WorkerStartStatusV1::Ready ||
        !grc1_worker_.bind_owner() ||
        grc1_gate_.initialize()!=trading_sim::CommitGateInitStatusV1::Ready)
      return abort(CausalRecoveryStatusV1::Grc1Unavailable);
    const auto frozen=grc1_gate_.freeze_for_causal();
    if (!frozen || !(*frozen==binding_.predecessor))
      return abort(CausalRecoveryStatusV1::PredecessorMismatch);
    grc1_worker_.stop();
    if (!projection_.begin_recovery())
      return abort(CausalRecoveryStatusV1::ReplayMismatch);
    if (!storage_.config_.route)
      storage_.recovery_legacy_outbox_path_=outbox_path_;
    if (storage_.start()!=PartitionStorageStartStatusV1::RecoveryRequired)
      return abort(CausalRecoveryStatusV1::SourceUnavailable);
    const auto events=storage_.recovered_ingress();
    const auto cuts=storage_.recovered_source_cuts();
    const auto causal=storage_.recovered_grc2();
    if (events.size()!=cuts.size() ||
        events.size()>std::numeric_limits<std::uint64_t>::max() ||
        causal.size()>std::numeric_limits<std::uint64_t>::max())
      return abort(CausalRecoveryStatusV1::SourceUnavailable);
    for (std::size_t i=0;i<events.size();++i) {
      if (events[i].report.envelope.producer_sequence!=i+1 ||
          cuts[i].prefix.sequence<i+1 || cuts[i].prefix.sequence>events.size() ||
          !same_stream(cuts[i].stream,binding_.ingress_genesis.stream) ||
          cuts[i].file.device!=binding_.ingress_genesis.file.device ||
          cuts[i].file.inode!=binding_.ingress_genesis.file.inode)
        return abort(CausalRecoveryStatusV1::SourceUnavailable);
    }
    std::vector<ResolvedIngressEventV1> resolved;
    resolved.reserve(events.size());
    if (storage_.config_.route) {
      const auto from_worker=storage_.recovered_resolved();
      if (from_worker.size()!=events.size())
        return abort(CausalRecoveryStatusV1::RouteUnavailable);
      resolved.assign(from_worker.begin(),from_worker.end());
    } else {
      bool resolved_ok=true;
      std::thread resolver_thread([&] {
        try {
          bool economic_seen=false;
          for (const auto& event:events)
            economic_seen=economic_seen || event.economic;
          std::optional<ems::DurableGrc1RouteOutboxV1> outbox;
          if (economic_seen) {
            if (!storage_.recovered_legacy_route_current_)
              storage_.recovered_legacy_route_current_=
                  storage_.capture_legacy_route_file(outbox_path_);
            if (!storage_.recovered_legacy_route_current_ ||
                !storage_.recovered_legacy_route_current_()) {
              resolved_ok=false;
              return;
            }
            outbox.emplace(outbox_path_,storage_.config_.grc1_path,
                ems::Gro2WalOpenModeV1::RecoverExisting);
            if (!outbox->healthy()) { resolved_ok=false; return; }
          }
          std::optional<BackgroundIngressResolverV1> resolver;
          if (outbox) resolver.emplace(*outbox,manifest_,registry_,
              CancelEvidenceVerifierV1{});
          else resolver.emplace(manifest_,registry_,
              CancelEvidenceVerifierV1{});
          for (std::size_t i=0;i<events.size();++i) {
            if (events[i].correction) {
              if (storage_.recovered_correction_resolved_.size()!=events.size() ||
                  !storage_.recovered_correction_resolved_[i]) {
                resolved_ok=false;
                return;
              }
              resolved.push_back(*storage_.recovered_correction_resolved_[i]);
              continue;
            }
            if (events[i].cancel) {
              if (storage_.recovered_cancel_resolved_.size()!=events.size() ||
                  !storage_.recovered_cancel_resolved_[i]) {
                resolved_ok=false;
                return;
              }
              resolved.push_back(*storage_.recovered_cancel_resolved_[i]);
              continue;
            }
            execution::AsyncIngressCompletionV1 completion{};
            completion.report=events[i].report;
            completion.economic=events[i].economic;
            completion.cut=cuts[i];
            completion.cancel=events[i].cancel;
            completion.status=events[i].cancel ?
                execution::AsyncIngressCompletionStatusV1::CancelConverged :
                events[i].economic ?
                execution::AsyncIngressCompletionStatusV1::BusinessApplied :
                execution::AsyncIngressCompletionStatusV1::ClassifiedNoEconomic;
            completion.result={
                events[i].cancel ?
                    execution::IngressAppendStatus::DurableCommitted :
                events[i].economic ?
                    execution::IngressAppendStatus::BusinessApplied :
                    execution::IngressAppendStatus::ClassifiedNonEconomic,
                execution::AckLevel::BusinessApplied,
                events[i].cancel ? execution::AppendStatus::Added :
                events[i].economic ? execution::AppendStatus::Added :
                                     execution::AppendStatus::Invalid};
            const auto result=resolver->resolve_recovered(completion);
            if (result.status!=ResolveStatusV1::Resolved || !result.event) {
              resolved_ok=false;
              return;
            }
            resolved.push_back(*result.event);
          }
          // The storage worker rechecks this same file at activation. The
          // resolver's locked WAL must match it throughout route validation.
          if (outbox && (!outbox->healthy() ||
                         !storage_.recovered_legacy_route_current_()))
            resolved_ok=false;
        } catch (...) { resolved_ok=false; }
      });
      resolver_thread.join();
      if (!resolved_ok || resolved.size()!=events.size())
        return abort(CausalRecoveryStatusV1::RouteUnavailable);
    }
    CausalCorrectionEvidenceV1 correction_evidence;
    if (!state_.unbound_correction_applied_) {
      for (const auto& event:resolved) {
        if (!event.correction_) continue;
        if (!event.correction_publication_) {
          correction_evidence.clear();
          break;
        }
        correction_evidence.push_back(*event.correction_publication_);
      }
    }
    std::shared_ptr<const CausalCorrectionEvidenceV1> correction_publication;
    if (!correction_evidence.empty())
      correction_publication=std::make_shared<const CausalCorrectionEvidenceV1>(
          std::move(correction_evidence));
    if (capture_settlement && !correction_publication &&
        std::ranges::any_of(events,[](const auto& event) { return event.correction.has_value(); }))
      return abort(CausalRecoveryStatusV1::SourceUnavailable);
    std::vector<std::optional<Grc2RoutePermitV1>> recovered_permits;
    recovered_permits.reserve(causal.size());
    std::size_t applied{};
    for (std::size_t i=0;i<causal.size();++i) {
      const auto& record=causal[i].record;
      if (record.identity!=binding_.identity ||
          !(record.predecessor==binding_.predecessor) ||
          !(record.source_authority==binding_.source_authority) ||
          record.sequence!=i+1 || record.ingress.sequence<applied ||
          record.ingress.sequence>events.size())
        return abort(CausalRecoveryStatusV1::ReplayMismatch);
      if (record.ingress.sequence==0) {
        if (!(record.ingress==binding_.ingress_genesis))
          return abort(CausalRecoveryStatusV1::ReplayMismatch);
      } else if (!matches_cut(record.ingress,
                             cuts[record.ingress.sequence-1])) {
        return abort(CausalRecoveryStatusV1::ReplayMismatch);
      }
      while (applied<record.ingress.sequence) {
        const auto result=projection_.apply(resolved[applied]);
        if (result.status!=ApplyIngressStatusV1::Applied &&
            result.status!=ApplyIngressStatusV1::ClassifiedNoEconomic)
          return abort(CausalRecoveryStatusV1::ReplayMismatch);
        ++applied;
      }
      const auto prepared=state_.prepare_causal(record.command);
      if (!prepared.recordable() ||
          prepared.status()!=record.prepared_status ||
          prepared.prospective_token().value_or(0)!=
              record.prospective_token)
        return abort(CausalRecoveryStatusV1::ReplayMismatch);
      const auto business=state_.apply(prepared);
      if (!result_matches(record,business))
        return abort(CausalRecoveryStatusV1::ReplayMismatch);
      if (record.prepared_status==trading_sim::RiskOmsStatusV1::Ready) {
        recovered_permits.emplace_back(Grc2RoutePermitV1(
            causal[i],*business.admission,*business.hold,true));
      } else {
        recovered_permits.emplace_back(std::nullopt);
      }
    }
    while (applied<events.size()) {
      const auto result=projection_.apply(resolved[applied]);
      if (result.status!=ApplyIngressStatusV1::Applied &&
          result.status!=ApplyIngressStatusV1::ClassifiedNoEconomic)
        return abort(CausalRecoveryStatusV1::ReplayMismatch);
      ++applied;
    }
    trading_sim::Grc2IngressCutV1 final_cut=binding_.ingress_genesis;
    if (!cuts.empty()) {
      const auto& source=cuts.back();
      final_cut={source.stream,source.file,source.prefix.sequence,
                 source.prefix.byte_size,source.prefix.crc32};
    }
    if (!storage_.activate_recovered(final_cut,capture_settlement) ||
        !storage_.bind_owner() ||
        !grc2_gate_.resume_recovered(causal) ||
        !projection_.finish_recovery(final_cut))
      return abort(CausalRecoveryStatusV1::ActivationFailed);
    if (capture_settlement && !seal_settlement_evidence(final_cut,correction_publication))
      return abort(CausalRecoveryStatusV1::ReplayMismatch);
    if (correction_publication) {
      // Retain the startup snapshot through live owner replacements.
      projection_.startup_corrections_=correction_publication;
      projection_.correction_snapshot_=std::move(correction_publication);
      state_.unbound_correction_applied_=false;
    }
    recovered_permits_=std::move(recovered_permits);
    completed_=true;
    return CausalRecoveryStatusV1::Ready;
  } catch (...) {
    return abort(CausalRecoveryStatusV1::ReplayMismatch);
  }
}

} // namespace gtrader::execution_projection

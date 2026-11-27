#include <gtrader/positions/position_delta_projection_v2.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/execution_flow/source_registry.hpp>

#include <algorithm>
#include <limits>
#include <memory>
#include <set>

namespace gtrader::positions {

std::optional<PositionDeltaProjectionV2> PositionDeltaProjectionV2::rebuild(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const std::vector<CorrectionSourceLocationV2>& correction_locations) {
  if (!manifest.matches(registry) || !oms.healthy() ||
      !oms.path_identity_matches()) return std::nullopt;
  const auto oms_position=oms.journal_position();
  if (!oms_position) return std::nullopt;
  const auto key=[](const execution::IngressStreamV1& stream) {
    return std::tuple{stream.tenant_id,stream.producer_id,
                      stream.partition_key,stream.epoch};
  };
  using StreamKey=decltype(key(manifest.required().front()));
  std::map<StreamKey,const CorrectionSourceLocationV2*> contexts;
  for (const auto& location : correction_locations)
    if (!contexts.emplace(key(location.stream),&location).second)
      return std::nullopt;
  auto subscription=execution_flow::open_manifest_sources(manifest,registry);
  if (!subscription) return std::nullopt;
  struct OpenedCorrection {
    std::unique_ptr<execution_flow::DurableCorrectionRecoveryV2> checkpoint;
    std::unique_ptr<execution::DurableCorrectionJournalV2> journal;
  };
  std::vector<OpenedCorrection> correction_locks;
  std::set<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>> executions;
  std::set<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>> correction_ids;
  std::vector<std::pair<std::uint64_t,std::uint64_t>> watermarks;
  PositionDeltaProjectionV2 result;
  const auto [manifest_device,manifest_inode]=manifest.file_identity();
  PositionSnapshotTokenV2 token{manifest.generation(),manifest_device,
      manifest_inode,(*oms_position)[0],(*oms_position)[1],
      (*oms_position)[2],{}};
  std::map<StreamKey,std::pair<std::uint64_t,std::uint64_t>> identities;
  for (const auto& source : registry.sources())
    if (!identities.emplace(key(source.stream),
            std::pair{source.device,source.inode}).second)
      return std::nullopt;
  const auto add=[&](const Key& position,std::int64_t change) {
    auto& current=result.deltas_[position];
    if ((change>0 && current>std::numeric_limits<std::int64_t>::max()-change) ||
        (change<0 && current<std::numeric_limits<std::int64_t>::min()-change))
      return false;
    current+=change;
    return true;
  };
  for (const auto& journal : subscription->sources) {
    const auto stream=journal->stream();
    const auto facts=journal->ledger().snapshot();
    for (const auto& fact : facts) {
      if (fact.envelope.tenant_id!=stream.tenant_id ||
          fact.envelope.producer_id!=stream.producer_id ||
          fact.envelope.partition_key!=stream.partition_key ||
          !executions.emplace(fact.envelope.tenant_id,fact.venue_id,
              fact.venue_session_id,fact.execution_id).second)
        return std::nullopt;
    }
    watermarks.emplace_back(journal->last_durable_sequence(),
                            journal->last_classified_sequence());
    const auto identity=identities.find(key(stream));
    if (identity==identities.end()) return std::nullopt;
    PositionSnapshotSourceV2 source{stream,identity->second.first,
        identity->second.second,journal->last_durable_sequence(),
        journal->last_classified_sequence(),facts.size(),0,0,0,false};
    const auto found=contexts.find(key(stream));
    if (found==contexts.end()) {
      if (!journal->raw_corrections().empty() ||
          journal->last_durable_sequence()!=
              journal->last_classified_sequence()) return std::nullopt;
      for (const auto& fact : facts) {
        if (fact.quantity_lots>
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
          return std::nullopt;
        const auto lots=static_cast<std::int64_t>(fact.quantity_lots);
        if (!add({fact.envelope.tenant_id,fact.account_id,fact.instrument_id},
                 fact.side==contracts::Side::Buy ? lots : -lots))
          return std::nullopt;
      }
      token.sources.push_back(source);
      continue;
    }
    const auto& location=*found->second;
    auto checkpoint=std::make_unique<execution_flow::DurableCorrectionRecoveryV2>(
        location.checkpoint_path);
    if (!checkpoint->healthy() || !checkpoint->checkpointed() ||
        !checkpoint->binding().correction_file.device)
      return std::nullopt;
    auto corrections=std::make_unique<execution::DurableCorrectionJournalV2>(
        location.correction_path,
        execution::CorrectionJournalOpenModeV2::RecoverExisting,
        checkpoint->binding().correction_file);
    if (!corrections->healthy()) return std::nullopt;
    const auto correction_file=corrections->file_identity();
    if (!correction_file) return std::nullopt;
    for (const auto& correction : corrections->records())
      if (!correction_ids.emplace(correction.tenant_id,correction.venue_id,
              correction.target.venue_session_id,
              correction.correction_id).second) return std::nullopt;
    auto contribution=rebuild(*journal,*corrections,oms,*checkpoint);
    if (!contribution) return std::nullopt;
    for (const auto& [position,change] : contribution->deltas_)
      if (!add(position,change)) return std::nullopt;
    source.correction_id=checkpoint->binding().correction_id;
    source.correction_device=correction_file->device;
    source.correction_inode=correction_file->inode;
    source.reconciled=true;
    token.sources.push_back(source);
    correction_locks.push_back(
        {std::move(checkpoint),std::move(corrections)});
    contexts.erase(found);
  }
  if (!contexts.empty() || !manifest.matches(registry) ||
      oms.journal_position()!=oms_position) return std::nullopt;
  for (std::size_t i=0;i<subscription->sources.size();++i) {
    const auto& journal=*subscription->sources[i];
    if (!journal.path_identity_matches() ||
        journal.last_durable_sequence()!=watermarks[i].first ||
        journal.last_classified_sequence()!=watermarks[i].second)
      return std::nullopt;
  }
  for (const auto& lock : correction_locks)
    if (!lock.checkpoint->path_identity_matches() ||
        !lock.journal->path_identity_matches()) return std::nullopt;
  std::sort(token.sources.begin(),token.sources.end(),[&](const auto& a,
      const auto& b) { return key(a.stream)<key(b.stream); });
  result.snapshot_token_=std::move(token);
  return result;
}

std::optional<PositionDeltaProjectionV2> PositionDeltaProjectionV2::rebuild(
    const execution::ExecutionIngressJournal& ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    const oms::DurableReservationLedger& oms) {
  return rebuild_checked(ingress,corrections,oms,nullptr);
}
std::optional<PositionDeltaProjectionV2> PositionDeltaProjectionV2::rebuild(
    const execution::ExecutionIngressJournal& ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableCorrectionRecoveryV2& checkpoint) {
  return rebuild_checked(ingress,corrections,oms,&checkpoint);
}
std::optional<PositionDeltaProjectionV2> PositionDeltaProjectionV2::rebuild_checked(
    const execution::ExecutionIngressJournal& ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableCorrectionRecoveryV2* checkpoint) {
  if (!ingress.healthy() || !corrections.healthy() || !oms.healthy() ||
      !ingress.path_identity_matches() ||
      !corrections.path_identity_matches() ||
      !oms.path_identity_matches())
    return std::nullopt;
  const auto stream=ingress.stream();
  execution::ExecutionCorrectionLedgerV2 chains;
  const auto facts=ingress.ledger().snapshot();
  for (const auto& fact:facts) {
    if (fact.envelope.tenant_id!=stream.tenant_id ||
        fact.envelope.producer_id!=stream.producer_id ||
        fact.envelope.partition_key!=stream.partition_key ||
        chains.append_original(
            {fact.envelope.tenant_id,fact.venue_id,
             fact.venue_session_id,fact.execution_id},
            fact.quantity_lots,
            {fact.envelope.tenant_id,fact.envelope.producer_id,
             fact.envelope.partition_key,stream.epoch,
             fact.envelope.event_id})!=execution::CorrectionStatusV2::Applied)
      return std::nullopt;
  }
  if (corrections.replay_into(chains)!=execution::CorrectionStatusV2::Applied)
    return std::nullopt;
  if (ingress.raw_corrections().size()!=corrections.records().size())
    return std::nullopt;
  const auto classified=ingress.last_classified_sequence();
  const auto durable=ingress.last_durable_sequence();
  if (corrections.records().empty()) {
    if (classified!=durable) return std::nullopt;
  } else {
    const auto correction_sequence=corrections.records().front().producer_sequence;
    const bool legacy_tail=
        classified!=std::numeric_limits<std::uint64_t>::max() &&
        classified+1==correction_sequence && durable==correction_sequence;
    const auto classification_tail=ingress.observed_classification_tail();
    const bool durably_classified=classified==durable &&
        correction_sequence<=durable &&
        classification_tail && classification_tail->empty();
    if (correction_sequence==0 ||
        (!legacy_tail && !durably_classified))
      return std::nullopt;
  }
  if (!corrections.records().empty() &&
      (!checkpoint || !checkpoint->checkpointed() ||
       !checkpoint->path_identity_matches() ||
       corrections.records().size()!=1)) return std::nullopt;
  for (const auto& correction:corrections.records()) {
    const auto& binding=checkpoint->binding();
    if (binding.correction_file.device &&
        !corrections.matches_file_identity(binding.correction_file))
      return std::nullopt;
    if (binding.target.tie()!=correction.target.tie() ||
        binding.correction_id!=correction.correction_id ||
        binding.correction_source.tie()!=correction.source_key.tie() ||
        binding.original_source.tie()!=correction.target_source_key.tie())
      return std::nullopt;
    const auto& raw=ingress.raw_corrections();
    if (std::none_of(raw.begin(),raw.end(),[&](const auto& event) {
          return event.tie()==correction.tie();
        })) return std::nullopt;
    const auto fact=std::find_if(facts.begin(),facts.end(),[&](const auto& value) {
      return value.envelope.tenant_id==correction.tenant_id &&
             value.venue_id==correction.venue_id &&
             value.venue_session_id==correction.target.venue_session_id &&
             value.execution_id==correction.target.execution_id;
    });
    if (fact==facts.end()) return std::nullopt;
    if (correction.kind==execution::CorrectionKindV2::Replace) {
      if (!correction.replacement ||
          correction.replacement->account_id!=fact->account_id ||
          correction.replacement->instrument_id!=fact->instrument_id ||
          correction.replacement->side!=fact->side ||
          correction.replacement->order_id!=fact->order_id ||
          correction.replacement->order_revision!=fact->order_revision ||
          !oms.external_replacement_recorded(
              binding.oms_command_id,correction.tenant_id,
              correction.venue_id,correction.target.venue_session_id,
              correction.target.execution_id,correction.correction_id,
              fact->quantity_lots,fact->price_ticks,*correction.replacement))
        return std::nullopt;
    } else if (!oms.external_reverse_recorded(
                   correction.tenant_id,correction.target.execution_id,
                   correction.correction_id,fact->quantity_lots,
                   fact->order_id,fact->order_revision,fact->account_id,
                   fact->venue_id,fact->instrument_id,fact->side,
                   fact->venue_session_id)) return std::nullopt;
  }
  PositionDeltaProjectionV2 result;
  for (const auto& fact:facts) {
    const auto effective=chains.effective_lots(
        {fact.envelope.tenant_id,fact.venue_id,
         fact.venue_session_id,fact.execution_id});
    if (!effective ||
        *effective>static_cast<std::uint64_t>(
            std::numeric_limits<std::int64_t>::max())) return std::nullopt;
    const auto lots=static_cast<std::int64_t>(*effective);
    const auto change=fact.side==contracts::Side::Buy ? lots : -lots;
    auto& current=result.deltas_[{fact.envelope.tenant_id,
                                  fact.account_id,fact.instrument_id}];
    if ((change>0 && current>std::numeric_limits<std::int64_t>::max()-change) ||
        (change<0 && current<std::numeric_limits<std::int64_t>::min()-change))
      return std::nullopt;
    current+=change;
  }
  if (!ingress.path_identity_matches() ||
      !corrections.path_identity_matches() ||
      !oms.path_identity_matches() ||
      ingress.last_classified_sequence()!=classified ||
      ingress.last_durable_sequence()!=durable ||
      (checkpoint && !checkpoint->path_identity_matches()))
    return std::nullopt;
  return result;
}
std::optional<std::int64_t> PositionDeltaProjectionV2::delta_lots(
    std::uint64_t tenant,std::uint64_t account,
    std::uint64_t instrument) const {
  const auto it=deltas_.find({tenant,account,instrument});
  if (it==deltas_.end()) return std::nullopt;
  return it->second;
}

} // namespace gtrader::positions

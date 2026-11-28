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
  auto subscription=execution_flow::open_manifest_sources(manifest,registry);
  if (!subscription) return std::nullopt;
  std::vector<const execution::ExecutionIngressJournal*> sources;
  sources.reserve(subscription->sources.size());
  for (const auto& source:subscription->sources)
    sources.push_back(source.get());
  return rebuild_opened(manifest,registry,oms,correction_locations,sources);
}

std::optional<PositionDeltaProjectionV2>
PositionDeltaProjectionV2::rebuild_opened(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const std::vector<CorrectionSourceLocationV2>& correction_locations,
    const std::vector<const execution::ExecutionIngressJournal*>& sources,
    const std::vector<OpenedCorrectionSourceV2>& opened_corrections) {
  if (!manifest.matches(registry) || !oms.healthy() ||
      !oms.path_identity_matches() || sources.size()!=registry.sources().size())
    return std::nullopt;
  for (std::size_t i=0;i<sources.size();++i) {
    const auto* source=sources[i];
    const auto& registered=registry.sources()[i];
    if (!source || !source->healthy() || !source->path_identity_matches() ||
        source->path()!=registered.path ||
        std::tuple{source->stream().tenant_id,source->stream().producer_id,
                   source->stream().partition_key,source->stream().epoch}!=
        std::tuple{registered.stream.tenant_id,registered.stream.producer_id,
                   registered.stream.partition_key,registered.stream.epoch})
      return std::nullopt;
    const auto identity=source->file_identity();
    if (!identity || identity->device!=registered.device ||
        identity->inode!=registered.inode) return std::nullopt;
  }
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
  std::map<StreamKey,const OpenedCorrectionSourceV2*> supplied;
  for (const auto& item:opened_corrections)
    if (!supplied.emplace(key(item.stream),&item).second ||
        !contexts.count(key(item.stream))) return std::nullopt;
  if (!supplied.empty() && supplied.size()!=contexts.size())
    return std::nullopt;
  struct OpenedCorrection {
    std::unique_ptr<execution_flow::DurableCorrectionRecoveryV2> owned_checkpoint;
    std::unique_ptr<execution::DurableCorrectionJournalV2> owned_journal;
    const execution_flow::DurableCorrectionRecoveryV2* checkpoint{};
    const execution::DurableCorrectionJournalV2* journal{};
    StreamKey original_key;
    std::array<std::uint64_t,3> checkpoint_cut;
    std::array<std::uint64_t,3> logical_cut;
  };
  std::map<StreamKey,OpenedCorrection> correction_locks;
  std::map<StreamKey,const execution::ExecutionIngressJournal*> source_by_key;
  std::map<StreamKey,std::pair<std::uint64_t,std::uint32_t>> wal_cuts;
  for (const auto* source:sources) {
    const auto cut=source->validated_wal_cut();
    if (!cut ||
        !source_by_key.emplace(key(source->stream()),source).second ||
        !wal_cuts.emplace(key(source->stream()),*cut).second)
      return std::nullopt;
  }
  std::map<StreamKey,StreamKey> correction_targets;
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
  for (const auto& [source_key,location]:contexts) {
    if (!source_by_key.count(source_key)) return std::nullopt;
    std::unique_ptr<execution_flow::DurableCorrectionRecoveryV2>
        owned_checkpoint;
    const execution_flow::DurableCorrectionRecoveryV2* checkpoint{};
    const auto borrowed=supplied.find(source_key);
    if (borrowed==supplied.end()) {
      owned_checkpoint=
          std::make_unique<execution_flow::DurableCorrectionRecoveryV2>(
              location->checkpoint_path);
      checkpoint=owned_checkpoint.get();
    } else {
      checkpoint=borrowed->second->checkpoint;
    }
    if (!checkpoint || checkpoint->path()!=location->checkpoint_path ||
        std::tuple{checkpoint->binding().correction_source.tenant_id,
                   checkpoint->binding().correction_source.producer_id,
                   checkpoint->binding().correction_source.partition_key,
                   checkpoint->binding().correction_source.epoch}!=source_key)
      return std::nullopt;
    if (!checkpoint->healthy() || !checkpoint->checkpointed() ||
        !checkpoint->binding().correction_file.device)
      return std::nullopt;
    const auto checkpoint_cut=checkpoint->validated_checkpoint_cut();
    if (!checkpoint_cut) return std::nullopt;
    const auto& target=checkpoint->binding().original_source;
    const StreamKey original_key{target.tenant_id,target.producer_id,
                                 target.partition_key,target.epoch};
    if (!source_by_key.count(original_key) ||
        !correction_targets.emplace(original_key,source_key).second)
      return std::nullopt;
    std::unique_ptr<execution::DurableCorrectionJournalV2> owned_journal;
    const execution::DurableCorrectionJournalV2* corrections{};
    if (borrowed==supplied.end()) {
      owned_journal=std::make_unique<execution::DurableCorrectionJournalV2>(
          location->correction_path,
          execution::CorrectionJournalOpenModeV2::RecoverExisting,
          checkpoint->binding().correction_file);
      corrections=owned_journal.get();
    } else {
      corrections=borrowed->second->journal;
    }
    if (!corrections || corrections->path()!=location->correction_path)
      return std::nullopt;
    if (!corrections->healthy() || !corrections->file_identity() ||
        corrections->records().size()!=1)
      return std::nullopt;
    const auto correction_id=corrections->file_identity();
    if (correction_id->device!=checkpoint->binding().correction_file.device ||
        correction_id->inode!=checkpoint->binding().correction_file.inode)
      return std::nullopt;
    const auto logical_cut=corrections->validated_durable_cut(
        corrections->records().front());
    if (!logical_cut) return std::nullopt;
    for (const auto& correction:corrections->records()) {
      if (!correction_ids.emplace(correction.tenant_id,correction.venue_id,
              correction.target.venue_session_id,
              correction.correction_id).second) return std::nullopt;
      result.correction_revisions_.push_back({correction.tenant_id,
          correction.venue_id,correction.target.venue_session_id,
          correction.target.execution_id,correction.correction_id,
          correction.predecessor_revision,correction.revision});
    }
    correction_locks.emplace(source_key,OpenedCorrection{
        std::move(owned_checkpoint),std::move(owned_journal),checkpoint,
        corrections,original_key,
        *checkpoint_cut,*logical_cut});
  }
  for (const auto& [original_key,source_key]:correction_targets)
    if (original_key!=source_key && contexts.count(original_key))
      return std::nullopt;
  const auto add=[&](const Key& position,std::int64_t change) {
    auto& current=result.deltas_[position];
    if ((change>0 && current>std::numeric_limits<std::int64_t>::max()-change) ||
        (change<0 && current<std::numeric_limits<std::int64_t>::min()-change))
      return false;
    current+=change;
    return true;
  };
  for (const auto* journal : sources) {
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
    const auto found=correction_locks.find(key(stream));
    if (found==correction_locks.end()) {
      if (!journal->raw_corrections().empty() ||
          journal->last_durable_sequence()!=
              journal->last_classified_sequence()) return std::nullopt;
      if (!correction_targets.count(key(stream)))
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
    auto& correction=*found->second.journal;
    auto& checkpoint=*found->second.checkpoint;
    const auto original=source_by_key.find(found->second.original_key);
    if (original==source_by_key.end()) return std::nullopt;
    if (found->second.original_key!=key(stream))
      for (const auto& fact:facts) {
        if (fact.quantity_lots>
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
          return std::nullopt;
        const auto lots=static_cast<std::int64_t>(fact.quantity_lots);
        if (!add({fact.envelope.tenant_id,fact.account_id,fact.instrument_id},
                 fact.side==contracts::Side::Buy ? lots : -lots))
          return std::nullopt;
      }
    auto contribution=rebuild_checked(*original->second,*journal,
                                      correction,oms,&checkpoint);
    if (!contribution) return std::nullopt;
    for (const auto& [position,change] : contribution->deltas_)
      if (!add(position,change)) return std::nullopt;
    const auto correction_file=correction.file_identity();
    if (!correction_file) return std::nullopt;
    source.correction_id=checkpoint.binding().correction_id;
    source.correction_device=correction_file->device;
    source.correction_inode=correction_file->inode;
    source.reconciled=true;
    token.sources.push_back(source);
  }
  if (!manifest.matches(registry) ||
      oms.journal_position()!=oms_position) return std::nullopt;
  for (std::size_t i=0;i<sources.size();++i) {
    const auto& journal=*sources[i];
    if (!journal.path_identity_matches() ||
        journal.validated_wal_cut()!=wal_cuts.at(key(journal.stream())) ||
        journal.last_durable_sequence()!=watermarks[i].first ||
        journal.last_classified_sequence()!=watermarks[i].second)
      return std::nullopt;
  }
  for (const auto& [source_key,lock] : correction_locks)
    if (lock.checkpoint->validated_checkpoint_cut()!=lock.checkpoint_cut ||
        lock.journal->validated_durable_cut(
            lock.journal->records().front())!=lock.logical_cut)
      return std::nullopt;
  std::sort(token.sources.begin(),token.sources.end(),[&](const auto& a,
      const auto& b) { return key(a.stream)<key(b.stream); });
  result.executions_.assign(executions.begin(),executions.end());
  result.corrections_.assign(correction_ids.begin(),correction_ids.end());
  std::sort(result.correction_revisions_.begin(),
            result.correction_revisions_.end());
  result.snapshot_token_=std::move(token);
  return result;
}

std::optional<PositionDeltaProjectionV2> PositionDeltaProjectionV2::rebuild(
    const execution::ExecutionIngressJournal& ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    const oms::DurableReservationLedger& oms) {
  return rebuild_checked(ingress,ingress,corrections,oms,nullptr);
}
std::optional<PositionDeltaProjectionV2> PositionDeltaProjectionV2::rebuild(
    const execution::ExecutionIngressJournal& ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableCorrectionRecoveryV2& checkpoint) {
  return rebuild_checked(ingress,ingress,corrections,oms,&checkpoint);
}
std::optional<PositionDeltaProjectionV2> PositionDeltaProjectionV2::rebuild_checked(
    const execution::ExecutionIngressJournal& original_ingress,
    const execution::ExecutionIngressJournal& correction_ingress,
    const execution::DurableCorrectionJournalV2& corrections,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableCorrectionRecoveryV2* checkpoint) {
  if (!original_ingress.healthy() || !correction_ingress.healthy() ||
      !corrections.healthy() || !oms.healthy() ||
      !original_ingress.path_identity_matches() ||
      !correction_ingress.path_identity_matches() ||
      !corrections.path_identity_matches() ||
      !oms.path_identity_matches())
    return std::nullopt;
  const auto stream=original_ingress.stream();
  const auto correction_stream=correction_ingress.stream();
  execution::ExecutionCorrectionLedgerV2 chains;
  const auto facts=original_ingress.ledger().snapshot();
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
  if (correction_ingress.raw_corrections().size()!=corrections.records().size())
    return std::nullopt;
  const auto classified=correction_ingress.last_classified_sequence();
  const auto durable=correction_ingress.last_durable_sequence();
  bool durably_classified=false;
  if (corrections.records().empty()) {
    if (classified!=durable) return std::nullopt;
  } else {
    const auto correction_sequence=corrections.records().front().producer_sequence;
    const bool legacy_tail=&original_ingress==&correction_ingress &&
        classified!=std::numeric_limits<std::uint64_t>::max() &&
        classified+1==correction_sequence && durable==correction_sequence;
    const auto classification_tail=
        correction_ingress.observed_classification_tail();
    durably_classified=classified==durable &&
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
  std::optional<std::array<std::uint64_t,3>> logical_cut;
  for (const auto& correction:corrections.records()) {
    logical_cut=corrections.validated_durable_cut(correction);
    if (!logical_cut || !correction_ingress.validated_raw_correction_cut(
            correction)) return std::nullopt;
    if (durably_classified &&
        correction_ingress.validated_classification_cut(correction)!=logical_cut)
      return std::nullopt;
    const auto& binding=checkpoint->binding();
    if (binding.correction_file.device &&
        !corrections.matches_file_identity(binding.correction_file))
      return std::nullopt;
    if (binding.target.tie()!=correction.target.tie() ||
        binding.correction_id!=correction.correction_id ||
        binding.correction_source.tie()!=correction.source_key.tie() ||
        binding.original_source.tie()!=correction.target_source_key.tie() ||
        std::tuple{correction.source_key.tenant_id,
                   correction.source_key.producer_id,
                   correction.source_key.partition_key,
                   correction.source_key.epoch}!=
            std::tuple{correction_stream.tenant_id,
                       correction_stream.producer_id,
                       correction_stream.partition_key,
                       correction_stream.epoch} ||
        std::tuple{correction.target_source_key.tenant_id,
                   correction.target_source_key.producer_id,
                   correction.target_source_key.partition_key,
                   correction.target_source_key.epoch}!=
            std::tuple{stream.tenant_id,stream.producer_id,
                       stream.partition_key,stream.epoch})
      return std::nullopt;
    const auto& raw=correction_ingress.raw_corrections();
    if (std::none_of(raw.begin(),raw.end(),[&](const auto& event) {
          return event.tie()==correction.tie();
        })) return std::nullopt;
    const auto fact=std::find_if(facts.begin(),facts.end(),[&](const auto& value) {
      return value.envelope.tenant_id==correction.tenant_id &&
             value.venue_id==correction.venue_id &&
             value.venue_session_id==correction.target.venue_session_id &&
             value.execution_id==correction.target.execution_id;
    });
    if (fact==facts.end() ||
        fact->envelope.event_id!=correction.target_source_key.event_id)
      return std::nullopt;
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
  if (!original_ingress.path_identity_matches() ||
      !correction_ingress.path_identity_matches() ||
      !corrections.path_identity_matches() ||
      !oms.path_identity_matches() ||
      correction_ingress.last_classified_sequence()!=classified ||
      correction_ingress.last_durable_sequence()!=durable ||
      (checkpoint && !checkpoint->path_identity_matches()))
    return std::nullopt;
  if (!corrections.records().empty()) {
    const auto& correction=corrections.records().front();
    if (corrections.validated_durable_cut(correction)!=logical_cut ||
        !correction_ingress.validated_raw_correction_cut(correction) ||
        (durably_classified &&
         correction_ingress.validated_classification_cut(correction)!=logical_cut))
      return std::nullopt;
  }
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

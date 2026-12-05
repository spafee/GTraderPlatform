#include <gtrader/positions/position_delta_projection_v2.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/execution_flow/source_registry.hpp>
#include <gtrader/execution_flow/active_source_prefix_cut_v1.hpp>

#include <algorithm>
#include <limits>
#include <memory>
#include <set>

namespace gtrader::positions {

std::optional<PositionDeltaProjectionV2>
PositionDeltaProjectionV2::rebuild_from_baseline(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalFactArchiveV1& archive,
    const execution_flow::HistoricalBaselineReferenceV1& reference,
    const execution_flow::RetiredLineageProofV1& proof,
    const std::vector<const execution::ExecutionIngressJournal*>& active_sources,
    const std::vector<CorrectionSourceLocationV2>& corrections,
    const std::vector<OpenedCorrectionSourceV2>& opened_corrections) {
  if (!corrections.empty() || !opened_corrections.empty() ||
      !manifest.matches(registry) || !oms.healthy() ||
      !oms.path_identity_matches() ||
      !execution_flow::HistoricalFactArchiveV1::supports_retired_metadata(
          reference.archive_version) ||
      reference.archive_version!=archive.format_version() ||
      reference.baseline_version!=1 ||
      reference.archive_path!=archive.path() ||
      reference.archive_cut!=archive.bound_cut() ||
      active_sources.size()+1!=registry.sources().size())
    return std::nullopt;
  const auto live=execution_flow::RetiredLineageProofV1::recover(
      proof.transition_path(),proof.history_path(),proof.current_path(),
      archive,registry,manifest,proof.current_cut(),{},
      execution_flow::RetiredWalAccessV1::MetadataOnly);
  if (!live || live->archive_source_index()!=proof.archive_source_index())
    return std::nullopt;
  const auto format=execution_flow::MaterializedBaselineFormatV1::recover(
      reference.baseline_path,reference.baseline_cut,*live,archive,registry,
      manifest,execution_flow::RetiredWalAccessV1::MetadataOnly);
  if (!format || format->reference().archive_path!=reference.archive_path ||
      format->reference().archive_cut!=reference.archive_cut ||
      format->reference().baseline_cut!=reference.baseline_cut ||
      format->payload().oms.path!=oms.path()) return std::nullopt;
  return rebuild_verified({reference,*live,std::nullopt,
      {live->archive_source_index()},archive,&manifest,&registry,&oms,
      {},{},{}},
      format->payload(),active_sources);
}

std::optional<PositionDeltaProjectionV2>
PositionDeltaProjectionV2::rebuild_from_cumulative_baseline(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const execution_flow::HistoricalBaselineReferenceV2& reference,
    const std::vector<const execution::ExecutionIngressJournal*>&
        active_sources) {
  if (!manifest.matches(registry) || !oms.healthy() ||
      !oms.path_identity_matches()) return std::nullopt;
  const auto verified=execution_flow::CumulativeBaselineFormatV2::recover(
      reference,registry,manifest,active_sources);
  const auto archive=execution_flow::HistoricalFactArchiveV1::recover(
      reference.archive.path,reference.archive.cut);
  const auto frame=execution_flow::MaterializedBaselineFormatV1::inspect_frame(
      reference.baseline.path,reference.baseline.cut);
  if (!verified || !archive || !frame ||
      frame->payload.oms.path!=oms.path() ||
      !execution_flow::MaterializedBaselineFormatV1::
          verify_payload_evidence(frame->payload)) return std::nullopt;
  std::set<std::size_t> retired_indices;
  for (const auto& role:verified->retired_sources())
    if (!retired_indices.insert(role.source_index).second)
      return std::nullopt;
  const execution_flow::HistoricalBaselineReferenceV1 latest{
      reference.archive.path,reference.archive.cut,
      reference.baseline.path,reference.baseline.cut,
      reference.archive_version,reference.baseline_version};
  return rebuild_verified({latest,std::nullopt,reference,
      std::move(retired_indices),*archive,&manifest,&registry,&oms,
      {},{},{}},
      frame->payload,active_sources);
}

std::optional<PositionDeltaProjectionV2>
PositionDeltaProjectionV2::rebuild_verified(
    BaselineState state,
    const execution_flow::MaterializedBaselinePayloadV1& payload,
    const std::vector<const execution::ExecutionIngressJournal*>&
        active_sources) {
  const auto& archive=state.archive;
  const auto& manifest=*state.manifest;
  const auto& registry=*state.registry;
  const auto& oms=*state.oms;
  if (active_sources.size()+state.retired_indices.size()!=
      registry.sources().size()) return std::nullopt;
  const auto oms_cut=oms.journal_position();
  if (!oms_cut) return std::nullopt;
  PositionDeltaProjectionV2 result;
  std::set<FactIdentity> identities,correction_ids;
  execution::ExecutionCorrectionLedgerV2 chains;
  std::vector<execution::TradeReportV1> archived_trades;
  std::vector<execution::ExecutionCorrectionV2> archived_corrections;
  const auto add=[&](const execution::TradeReportV1& fact,
                     std::uint64_t effective_lots) {
    if (effective_lots>static_cast<std::uint64_t>(
            std::numeric_limits<std::int64_t>::max())) return false;
    const auto lots=static_cast<std::int64_t>(effective_lots);
    const auto change=fact.side==contracts::Side::Buy ? lots : -lots;
    auto& current=result.deltas_[{fact.envelope.tenant_id,
        fact.account_id,fact.instrument_id}];
    if ((change>0 && current>std::numeric_limits<std::int64_t>::max()-change) ||
        (change<0 && current<std::numeric_limits<std::int64_t>::min()-change))
      return false;
    current+=change;
    return true;
  };
  for (const auto& item:archive.facts()) {
    if (const auto* fact=std::get_if<execution::TradeReportV1>(&item.value)) {
      const auto& source=archive.sources()[item.source_index].prefix.stream;
      if (!identities.emplace(fact->envelope.tenant_id,fact->venue_id,
              fact->venue_session_id,fact->execution_id).second ||
          chains.append_original(
              {fact->envelope.tenant_id,fact->venue_id,
               fact->venue_session_id,fact->execution_id},
              fact->quantity_lots,
              {fact->envelope.tenant_id,fact->envelope.producer_id,
               fact->envelope.partition_key,source.epoch,
               fact->envelope.event_id})!=
              execution::CorrectionStatusV2::Applied)
        return std::nullopt;
      archived_trades.push_back(*fact);
    } else if (const auto* correction=
                   std::get_if<execution::ExecutionCorrectionV2>(&item.value))
      archived_corrections.push_back(*correction);
  }
  std::sort(archived_corrections.begin(),archived_corrections.end(),
      [](const auto& a,const auto& b) {
        return std::tie(a.target.tenant_id,a.target.venue_id,
                        a.target.venue_session_id,a.target.execution_id,
                        a.revision)<
               std::tie(b.target.tenant_id,b.target.venue_id,
                        b.target.venue_session_id,b.target.execution_id,
                        b.revision);
      });
  for (const auto& correction:archived_corrections) {
    if (chains.apply(correction)!=execution::CorrectionStatusV2::Applied ||
        !correction_ids.emplace(correction.tenant_id,correction.venue_id,
             correction.target.venue_session_id,
             correction.correction_id).second) return std::nullopt;
    result.correction_revisions_.push_back({correction.tenant_id,
        correction.venue_id,correction.target.venue_session_id,
        correction.target.execution_id,correction.correction_id,
        correction.predecessor_revision,correction.revision});
  }
  for (const auto& fact:archived_trades) {
    const auto effective=chains.effective_lots(
        {fact.envelope.tenant_id,fact.venue_id,
         fact.venue_session_id,fact.execution_id});
    if (!effective || !add(fact,*effective)) return std::nullopt;
  }
  std::sort(result.correction_revisions_.begin(),
            result.correction_revisions_.end());
  std::vector<execution_flow::MaterializedLotV1> archived_lots;
  for (const auto& [key,lots]:result.deltas_)
    archived_lots.push_back({std::get<0>(key),std::get<1>(key),
                             std::get<2>(key),lots});
  std::vector<execution_flow::MaterializedFactIdentityV1> archived_ids;
  for (const auto& id:identities)
    archived_ids.push_back({std::get<0>(id),std::get<1>(id),
                            std::get<2>(id),std::get<3>(id)});
  std::vector<execution_flow::MaterializedFactIdentityV1> archived_correction_ids;
  for (const auto& id:correction_ids)
    archived_correction_ids.push_back({std::get<0>(id),std::get<1>(id),
                                       std::get<2>(id),std::get<3>(id)});
  std::vector<execution_flow::MaterializedCorrectionRevisionV1>
      archived_revisions;
  for (const auto& item:result.correction_revisions_)
    archived_revisions.push_back({item.tenant_id,item.venue_id,
        item.venue_session_id,item.execution_id,item.correction_id,
        item.predecessor_revision,item.revision});
  if (archived_lots!=payload.lots ||
      archived_ids!=payload.execution_identities ||
      archived_correction_ids!=payload.correction_identities ||
      archived_revisions!=payload.correction_revisions)
    return std::nullopt;
  std::vector<const execution::ExecutionIngressJournal*> sources(
      registry.sources().size());
  std::vector<std::pair<std::uint64_t,std::uint32_t>> cuts(
      registry.sources().size());
  for (const auto* source:active_sources) {
    if (!source || !source->healthy() || !source->path_identity_matches() ||
        source->gap_state() ||
        source->last_durable_sequence()!=source->last_classified_sequence())
      return std::nullopt;
    const auto identity=source->file_identity();
    if (!identity) return std::nullopt;
    const auto registered=std::find_if(registry.sources().begin(),
        registry.sources().end(),[&](const auto& item) {
          const auto stream=source->stream();
          return item.path==source->path() &&
              item.device==identity->device && item.inode==identity->inode &&
              std::tuple{item.stream.tenant_id,item.stream.producer_id,
                         item.stream.partition_key,item.stream.epoch}==
              std::tuple{stream.tenant_id,stream.producer_id,
                         stream.partition_key,stream.epoch};
        });
    if (registered==registry.sources().end()) return std::nullopt;
    const auto index=static_cast<std::size_t>(
        std::distance(registry.sources().begin(),registered));
    if (state.retired_indices.contains(index) || sources[index] ||
        (index<archive.sources().size() &&
         !archive.verify_source_prefix(registry,index,*source)))
      return std::nullopt;
    const auto cut=source->validated_wal_cut();
    if (!cut) return std::nullopt;
    sources[index]=source;cuts[index]=*cut;
  }
  for (std::size_t i=0;i<sources.size();++i) {
    const auto* source=sources[i];
    if (state.retired_indices.contains(i)) {
      if (source) return std::nullopt;
      continue;
    }
    if (!source) return std::nullopt;
    const auto floor=i<archive.sources().size() ?
        archive.sources()[i].prefix.classified_sequence : 0;
    for (const auto& fact:source->ledger().snapshot())
      if (fact.envelope.producer_sequence>floor) {
        if (!identities.emplace(fact.envelope.tenant_id,fact.venue_id,
                fact.venue_session_id,fact.execution_id).second ||
            !add(fact,fact.quantity_lots)) return std::nullopt;
      }
    for (const auto& correction:source->raw_corrections())
      if (correction.producer_sequence>floor) return std::nullopt;
  }
  result.executions_.assign(identities.begin(),identities.end());
  result.corrections_.assign(correction_ids.begin(),correction_ids.end());
  const auto [manifest_device,manifest_inode]=manifest.file_identity();
  result.snapshot_token_={manifest.generation(),manifest_device,
      manifest_inode,(*oms_cut)[0],(*oms_cut)[1],(*oms_cut)[2],{}};
  for (std::size_t i=0;i<sources.size();++i) {
    const auto* source=sources[i];
    if (!source) continue;
    const auto identity=source->file_identity();
    if (!identity) return std::nullopt;
    PositionSnapshotSourceV2 state{source->stream(),identity->device,
        identity->inode,source->last_durable_sequence(),
        source->last_classified_sequence(),
        static_cast<std::uint64_t>(source->ledger().snapshot().size()),
        0,0,0,false};
    for (const auto& fact:archive.facts())
      if (fact.source_index==i) {
        if (const auto* correction=
                std::get_if<execution::ExecutionCorrectionV2>(&fact.value)) {
          state.correction_id=correction->correction_id;
          state.correction_device=fact.correction_cut[0];
          state.correction_inode=fact.correction_cut[1];
          state.reconciled=true;
        }
      }
    result.snapshot_token_->sources.push_back(state);
  }
  std::sort(result.snapshot_token_->sources.begin(),
            result.snapshot_token_->sources.end(),
            [](const auto& a,const auto& b) {
              const auto key=[](const auto& s) {
                return std::tuple{s.tenant_id,s.producer_id,
                                  s.partition_key,s.epoch};
              };
              return key(a.stream)<key(b.stream);
            });
  state.active_sources=std::move(sources);
  state.wal_cuts=std::move(cuts);
  state.oms_cut=*oms_cut;
  result.baseline_=std::move(state);
  if (!result.baseline_matches()) return std::nullopt;
  return result;
}

bool PositionDeltaProjectionV2::baseline_matches() const {
  if (!baseline_) return true;
  const auto& state=*baseline_;
  if (!state.manifest || !state.registry || !state.oms ||
      !state.manifest->matches(*state.registry) ||
      state.oms->journal_position()!=state.oms_cut)
    return false;
  const auto archive=execution_flow::HistoricalFactArchiveV1::recover(
      state.reference.archive_path,state.reference.archive_cut);
  if (!archive ||
      archive->format_version()!=state.reference.archive_version) return false;
  for (std::size_t i=0;i<state.active_sources.size();++i) {
    const auto* source=state.active_sources[i];
    if (state.retired_indices.contains(i)) {
      if (source) return false;
      continue;
    }
    if (!source || !source->healthy() || !source->path_identity_matches() ||
        source->last_durable_sequence()!=source->last_classified_sequence() ||
        source->validated_wal_cut()!=state.wal_cuts[i] ||
        (i<archive->sources().size() &&
         !archive->verify_source_prefix(*state.registry,i,*source)))
      return false;
  }
  if (state.cumulative) {
    std::vector<const execution::ExecutionIngressJournal*> active;
    for (const auto* source:state.active_sources)
      if (source) active.push_back(source);
    const auto verified=execution_flow::CumulativeBaselineFormatV2::recover(
        *state.cumulative,*state.registry,*state.manifest,active);
    if (!verified || verified->retired_sources().size()!=
                     state.retired_indices.size()) return false;
    for (const auto& role:verified->retired_sources())
      if (!state.retired_indices.contains(role.source_index)) return false;
  } else {
    if (!state.proof || state.retired_indices!=
        std::set<std::size_t>{state.proof->archive_source_index()})
      return false;
    const auto proof=execution_flow::RetiredLineageProofV1::recover(
        state.proof->transition_path(),state.proof->history_path(),
        state.proof->current_path(),*archive,*state.registry,*state.manifest,
        state.proof->current_cut(),{},
        execution_flow::RetiredWalAccessV1::MetadataOnly);
    if (!proof || proof->archive_source_index()!=
            state.proof->archive_source_index() ||
        !execution_flow::MaterializedBaselineFormatV1::recover(
            state.reference.baseline_path,state.reference.baseline_cut,
            *proof,*archive,*state.registry,*state.manifest,
            execution_flow::RetiredWalAccessV1::MetadataOnly)) return false;
  }
  for (std::size_t i=0;i<state.active_sources.size();++i) {
    const auto* source=state.active_sources[i];
    if (source && !source->observed_wal_matches_disk(state.wal_cuts[i]))
      return false;
  }
  return state.manifest->matches(*state.registry) &&
         state.oms->journal_position()==state.oms_cut;
}

std::optional<PositionDeltaProjectionV2> PositionDeltaProjectionV2::rebuild(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const oms::DurableReservationLedger& oms,
    const std::vector<CorrectionSourceLocationV2>& correction_locations,
    execution::IngressReconciliationVerifierV1 verify_reconciliation,
    std::function<bool(const execution::TradeReportV1&)> recovery_admission) {
  auto subscription=execution_flow::open_manifest_sources(
      manifest,registry,std::move(verify_reconciliation),
      std::move(recovery_admission));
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
  const auto oms_cut=oms.validated_journal_cut();
  const auto registry_cut=registry.capture_cut();
  if (!oms_cut || !registry_cut) return std::nullopt;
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
    std::array<std::uint64_t,4> checkpoint_cut;
    std::array<std::uint64_t,4> logical_cut;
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
      manifest_inode,(*oms_cut)[0],(*oms_cut)[1],
      (*oms_cut)[2],{}};
  token.observed_oms_cut=oms_cut;
  token.observed_registry_cut=std::array<std::uint64_t,4>{registry_cut->device,
      registry_cut->inode,registry_cut->byte_size,registry_cut->prefix_crc32};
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
    const auto checkpoint_cut=checkpoint->validated_checkpoint_fingerprint();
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
    const auto logical_cut=corrections->validated_durable_fingerprint(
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
    source.observed_wal_cut=wal_cuts.at(key(stream));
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
    source.observed_correction_cut=found->second.logical_cut;
    source.observed_recovery_cut=found->second.checkpoint_cut;
    token.sources.push_back(source);
  }
  if (!manifest.matches(registry)) return std::nullopt;
  for (std::size_t i=0;i<sources.size();++i) {
    const auto& journal=*sources[i];
    if (!journal.path_identity_matches() ||
        journal.validated_wal_cut()!=wal_cuts.at(key(journal.stream())) ||
        journal.last_durable_sequence()!=watermarks[i].first ||
        journal.last_classified_sequence()!=watermarks[i].second)
      return std::nullopt;
  }
  for (const auto& [source_key,lock] : correction_locks)
    if (lock.checkpoint->validated_checkpoint_fingerprint()!=lock.checkpoint_cut ||
        lock.journal->validated_durable_fingerprint(
            lock.journal->records().front())!=lock.logical_cut)
      return std::nullopt;
  // A later source verifier can advance an earlier source. Compare all
  // original cuts again without invoking any verifier before publication.
  for (const auto* source:sources)
    if (!source->observed_wal_matches_disk(wal_cuts.at(key(source->stream()))))
      return std::nullopt;
  if (!manifest.matches(registry) ||
      oms.validated_journal_cut()!=oms_cut ||
      !registry.verify_cut(*registry_cut,execution_flow::SourceCutMatchMode::Exact))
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
  const auto oms_position=oms.journal_position();
  const auto logical_position=corrections.journal_position();
  const auto recovery_position=checkpoint ? checkpoint->journal_position() :
                                            std::nullopt;
  if (!oms_position || !logical_position ||
      (checkpoint && !recovery_position)) return std::nullopt;
  const auto original_cut=original_ingress.validated_wal_cut();
  const bool shared_source=&original_ingress==&correction_ingress;
  const auto correction_cut=shared_source ? original_cut :
      correction_ingress.validated_wal_cut();
  if (!original_cut || !correction_cut ||
      !corrections.healthy() || !oms.healthy() ||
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
  const auto records=corrections.records();
  for (const auto& correction:records) {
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
  if (original_ingress.validated_wal_cut()!=original_cut ||
      (!shared_source &&
       correction_ingress.validated_wal_cut()!=correction_cut) ||
      !corrections.path_identity_matches() ||
      !oms.path_identity_matches() ||
      correction_ingress.last_classified_sequence()!=classified ||
      correction_ingress.last_durable_sequence()!=durable ||
      (checkpoint && !checkpoint->path_identity_matches()))
    return std::nullopt;
  if (!records.empty()) {
    const auto& correction=records.front();
    if (!correction_ingress.validated_raw_correction_cut(correction) ||
        (durably_classified &&
         correction_ingress.validated_classification_cut(correction)!=logical_cut) ||
        corrections.validated_durable_cut(correction)!=logical_cut)
      return std::nullopt;
  }
  if (checkpoint) {
    const auto current_recovery=records.empty() ? checkpoint->journal_position()
                                                : checkpoint->validated_checkpoint_cut();
    if (current_recovery!=recovery_position) return std::nullopt;
  }
  if (!original_ingress.observed_wal_matches_disk(*original_cut) ||
      (!shared_source &&
       !correction_ingress.observed_wal_matches_disk(*correction_cut)) ||
      oms.journal_position()!=oms_position ||
      corrections.journal_position()!=logical_position)
    return std::nullopt;
  return result;
}
std::optional<std::int64_t> PositionDeltaProjectionV2::delta_lots(
    std::uint64_t tenant,std::uint64_t account,
    std::uint64_t instrument) const {
  if (!baseline_matches()) return std::nullopt;
  const auto it=deltas_.find({tenant,account,instrument});
  if (it==deltas_.end()) return std::nullopt;
  return it->second;
}

} // namespace gtrader::positions

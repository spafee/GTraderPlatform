#include <gtrader/positions/position_delta_projection.hpp>
#include <gtrader/execution_flow/source_registry.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>

#include <algorithm>
#include <limits>
#include <set>
#include <utility>

namespace gtrader::positions {

std::optional<PositionDeltaProjectionV1> PositionDeltaProjectionV1::rebuild(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry) {
  if (!manifest.matches(registry)) return std::nullopt;
  auto opened=execution_flow::open_registered_sources(registry);
  if (!opened || opened->size()!=manifest.required().size())
    return std::nullopt;
  std::vector<std::reference_wrapper<const execution::ExecutionIngressJournal>>
      sources;
  std::vector<const execution::ExecutionIngressJournal*> journals;
  for (const auto& journal : *opened) {
    if (journal->last_durable_sequence()!=journal->last_classified_sequence())
      return std::nullopt;
    sources.push_back(*journal);
    journals.push_back(journal.get());
  }
  auto projection=rebuild(sources);
  if (!projection || !manifest.matches(registry)) return std::nullopt;
  const auto key=[](const execution::IngressStreamV1& stream) {
    return std::tuple{stream.tenant_id,stream.producer_id,
                      stream.partition_key,stream.epoch};
  };
  auto registered=registry.sources();
  std::sort(registered.begin(),registered.end(),[&](const auto& a,const auto& b) {
    return key(a.stream)<key(b.stream);
  });
  std::sort(journals.begin(),journals.end(),[&](const auto* a,const auto* b) {
    return key(a->stream())<key(b->stream());
  });
  const auto [device,inode]=manifest.file_identity();
  PositionSnapshotTokenV1 token{manifest.generation(),device,inode,{}};
  for (std::size_t i=0;i<registered.size();++i) {
    const auto& journal=*journals[i];
    const auto& cursor=projection->source_cursors_[i];
    if (key(registered[i].stream)!=key(cursor.stream) ||
        key(journal.stream())!=key(cursor.stream) ||
        !journal.path_identity_matches() ||
        journal.last_durable_sequence()!=journal.last_classified_sequence() ||
        journal.last_classified_sequence()!=cursor.last_classified_sequence)
      return std::nullopt;
    token.sources.push_back({cursor,journal.last_durable_sequence(),
                             registered[i].device,registered[i].inode});
  }
  if (!manifest.matches(registry)) return std::nullopt;
  projection->snapshot_token_=std::move(token);
  return projection;
}

std::optional<PositionDeltaProjectionV1>
PositionDeltaProjectionV1::rebuild_for_required_sources(
    const execution_flow::DurableIngressSourceRegistry& registry,
    const std::vector<execution::IngressStreamV1>& required) {
  if (required.empty() || required.size()!=registry.sources().size())
    return std::nullopt;
  const auto key=[](const execution::IngressStreamV1& stream) {
    return std::tuple{stream.tenant_id,stream.producer_id,
                      stream.partition_key,stream.epoch};
  };
  std::set<decltype(key(required.front()))> expected;
  for (const auto& stream : required)
    if (!expected.insert(key(stream)).second) return std::nullopt;
  for (const auto& source : registry.sources())
    if (expected.erase(key(source.stream))!=1) return std::nullopt;
  if (!expected.empty()) return std::nullopt;
  auto opened=execution_flow::open_registered_sources(registry);
  if (!opened || opened->size()!=required.size()) return std::nullopt;
  std::vector<std::reference_wrapper<const execution::ExecutionIngressJournal>>
      sources;
  sources.reserve(opened->size());
  for (const auto& journal : *opened) {
    if (journal->last_durable_sequence()!=journal->last_classified_sequence())
      return std::nullopt;
    sources.push_back(*journal);
  }
  auto projection=rebuild(sources);
  if (!registry.path_identity_matches()) return std::nullopt;
  for (const auto& journal : *opened)
    if (!journal->path_identity_matches() ||
        journal->last_durable_sequence()!=journal->last_classified_sequence())
      return std::nullopt;
  return projection;
}

std::optional<PositionDeltaProjectionV1> PositionDeltaProjectionV1::rebuild(
    const execution_flow::DurableIngressSourceRegistry& registry) {
  auto opened=execution_flow::open_registered_sources(registry);
  if (!opened) return std::nullopt;
  std::vector<std::reference_wrapper<const execution::ExecutionIngressJournal>>
      sources;
  sources.reserve(opened->size());
  for (const auto& journal : *opened) sources.push_back(*journal);
  auto projection=rebuild(sources);
  if (!projection || !registry.path_identity_matches()) return std::nullopt;
  for (const auto& journal : *opened)
    if (!journal->path_identity_matches()) return std::nullopt;
  return projection;
}

std::optional<PositionDeltaProjectionV1> PositionDeltaProjectionV1::rebuild(
    const execution::ExecutionIngressJournal& ingress) {
  return rebuild(std::vector<std::reference_wrapper<
      const execution::ExecutionIngressJournal>>{ingress});
}

std::optional<PositionDeltaProjectionV1> PositionDeltaProjectionV1::rebuild(
    const std::vector<std::reference_wrapper<
        const execution::ExecutionIngressJournal>>& sources) {
  if (sources.empty()) return std::nullopt;
  std::vector<const execution::ExecutionIngressJournal*> ordered;
  ordered.reserve(sources.size());
  for (const auto& source : sources) ordered.push_back(&source.get());
  const auto stream_key=[](const execution::IngressStreamV1& stream) {
    return std::tuple{stream.tenant_id,stream.producer_id,
                      stream.partition_key,stream.epoch};
  };
  std::sort(ordered.begin(),ordered.end(),[&](const auto* a,const auto* b) {
    return stream_key(a->stream())<stream_key(b->stream());
  });
  PositionDeltaProjectionV1 projection;
  using ExecutionKey=std::tuple<std::uint64_t,std::uint64_t,
                                std::uint64_t,std::uint64_t>;
  std::set<ExecutionKey> executions;
  std::vector<std::pair<std::uint64_t,std::uint32_t>> wal_cuts;
  wal_cuts.reserve(ordered.size());
  for (std::size_t i=0;i<ordered.size();++i) {
    const auto& ingress=*ordered[i];
    const auto cut=ingress.validated_wal_cut();
    if (!cut) return std::nullopt;
    wal_cuts.push_back(*cut);
    const auto stream=ingress.stream();
    if (i && stream_key(ordered[i-1]->stream())==stream_key(stream))
      return std::nullopt;
    const auto facts=ingress.ledger().snapshot();
    for (const auto& fact : facts) {
      if (fact.envelope.tenant_id!=stream.tenant_id ||
          fact.envelope.producer_id!=stream.producer_id ||
          fact.envelope.partition_key!=stream.partition_key ||
          !executions.emplace(fact.envelope.tenant_id,fact.venue_id,
              fact.venue_session_id,fact.execution_id).second ||
          fact.quantity_lots>
              static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        return std::nullopt;
      const auto lots=static_cast<std::int64_t>(fact.quantity_lots);
      const auto change=fact.side==contracts::Side::Buy ? lots : -lots;
      const Key key{fact.envelope.tenant_id,fact.account_id,fact.instrument_id};
      auto& current=projection.deltas_[key];
      if ((change>0 && current>std::numeric_limits<std::int64_t>::max()-change) ||
          (change<0 && current<std::numeric_limits<std::int64_t>::min()-change))
        return std::nullopt;
      current+=change;
    }
    if (projection.source_fact_count_>
        std::numeric_limits<std::size_t>::max()-facts.size())
      return std::nullopt;
    projection.source_fact_count_+=facts.size();
    projection.source_cursors_.push_back(
        {stream,ingress.last_classified_sequence(),facts.size()});
  }
  if (ordered.size()==1)
    projection.source_sequence_=projection.source_cursors_[0]
                                    .last_classified_sequence;
  for (std::size_t i=0;i<ordered.size();++i)
    if (ordered[i]->validated_wal_cut()!=wal_cuts[i]) return std::nullopt;
  // A later verifier can advance an earlier source, including classification
  // of an already durable fact without changing that source's WAL bytes.
  for (std::size_t i=0;i<ordered.size();++i) {
    const auto& ingress=*ordered[i];
    const auto& cursor=projection.source_cursors_[i];
    if (!ingress.observed_wal_matches_disk(wal_cuts[i]) ||
        ingress.last_classified_sequence()!=cursor.last_classified_sequence ||
        ingress.ledger().size()!=cursor.fact_count)
      return std::nullopt;
  }
  return projection;
}

std::optional<std::int64_t> PositionDeltaProjectionV1::delta_lots(
    std::uint64_t tenant_id, std::uint64_t account_id,
    std::uint64_t instrument_id) const {
  const auto found=deltas_.find({tenant_id,account_id,instrument_id});
  if (found==deltas_.end()) return std::nullopt;
  return found->second;
}

} // namespace gtrader::positions

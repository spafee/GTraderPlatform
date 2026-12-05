#include <gtrader/ems/crossing_gro2_route_outbox_v1.hpp>
#include <gtrader/execution_flow/durable_pair_recovery.hpp>
#include <gtrader/execution_flow/internal_pair_route_v1.hpp>
#include <gtrader/execution_flow/legacy_pair_migration_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <algorithm>
#include <bit>
#include <limits>
#include <tuple>

namespace gtrader::ems {
namespace {
using Cut=std::array<std::uint64_t,5>;

std::uint64_t path_hash(const std::filesystem::path& path) {
  std::uint64_t value=14695981039346656037ULL;
  for (const unsigned char byte:path.string()) {
    value^=byte;
    value*=1099511628211ULL;
  }
  return value;
}
bool same_stream(const execution::IngressStreamV1& a,
                 const execution::IngressStreamV1& b) {
  return a.tenant_id==b.tenant_id && a.producer_id==b.producer_id &&
      a.partition_key==b.partition_key && a.epoch==b.epoch;
}
const execution::ExecutionIngressJournal* find_source(
    const execution_flow::OpenedIngressSourcesV1& sources,
    const runtime::EventIdentityV1& event,std::uint64_t epoch) {
  for (const auto& source:sources) {
    if (!source) continue;
    const auto stream=source->stream();
    if (stream.tenant_id==event.tenant_id &&
        stream.producer_id==event.producer_id &&
        stream.partition_key==event.partition_key &&
        stream.epoch==epoch) return source.get();
  }
  return nullptr;
}
bool registered_cut_matches(
    const execution_flow::DurableIngressSourceRegistry& registry,
    const Cut& cut) {
  const execution_flow::RegisteredIngressSourceV1* found=nullptr;
  for (const auto& source:registry.sources()) {
    if (path_hash(source.path)!=cut[0]) continue;
    if (found) return false;
    found=&source;
  }
  return found && found->device==cut[1] && found->inode==cut[2] &&
      CrossingHoldHandoffV1::verify_file_prefix(found->path,cut);
}
std::array<std::uint64_t,6> owner_fields(
    const CrossingRouteOwnerV1& owner,
    const CrossingRouteWitnessV1& witness) {
  return {witness.device,witness.inode,witness.byte_size,
          witness.prefix_crc32,static_cast<std::uint64_t>(witness.kind),
          path_hash(owner.path())};
}
Gro2RecordV1 ready_record(const RoutePlanV1& plan,
    const execution::IngressStreamV1& external,
    const CrossingHoldHandoffWitnessV1& handoff) {
  Gro2RecordV1 record{};
  record.kind=Gro2KindV1::Ready;
  record.version=kGro2CrossingProofVersion;
  auto& f=record.fields;
  f[0]=plan.plan_id; f[1]=plan.intent_id; f[2]=plan.tenant_id;
  f[3]=plan.account_id; f[4]=plan.order_id;
  f[5]=plan.order_revision; f[6]=plan.reservation_id;
  f[7]=plan.venue_id; f[8]=plan.instrument_id;
  f[9]=plan.lots; f[10]=plan.risk_token;
  f[11]=static_cast<std::uint64_t>(plan.side);
  f[12]=std::bit_cast<std::uint64_t>(plan.limit_price_ticks);
  for (std::size_t i=0;i<handoff.size();++i) f[13+i]=handoff[i];
  f[18]=external.tenant_id; f[19]=external.producer_id;
  f[20]=external.partition_key; f[21]=external.epoch;
  f[46]=plan.expected_venue_session_id;
  return record;
}
std::optional<RoutePlanV1> decode_plan(const Gro2RecordV1& ready) {
  if (ready.kind!=Gro2KindV1::Ready ||
      ready.version!=kGro2CrossingProofVersion || !encode_gro2(ready))
    return std::nullopt;
  const auto& f=ready.fields;
  return RoutePlanV1{f[0],f[1],f[2],f[3],f[4],f[5],f[6],f[7],f[8],
      f[9],f[10],static_cast<contracts::Side>(f[11]),
      std::bit_cast<std::int64_t>(f[12]),f[46]};
}
CrossingHoldHandoffWitnessV1 handoff_witness(const Gro2RecordV1& ready) {
  const auto& fields=ready.fields;
  return {fields[13],fields[14],fields[15],fields[16],fields[17]};
}
template<class F> struct ScopeExit {
  F action;
  ~ScopeExit() { action(); }
};
} // namespace

std::optional<CrossingHoldHandoffPayloadV1>
CrossingGro2RouteOutboxV1::capture_payload(
    const CrossingGro2RouteInputV1& input,const RoutePlanV1& plan,
    const oms::DurableReservationLedger& oms,
    const risk::DurableQuantityRiskLedgerV1& risk,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    const CrossingRouteOwnerV1& owner) const {
  if (!manifest.matches(registry) ||
      input.route_witness.kind!=CrossingRouteKindV1::Gro2 ||
      input.route_witness.tenant!=plan.tenant_id ||
      input.route_witness.reservation!=plan.reservation_id ||
      input.route_witness.plan_id!=plan.plan_id ||
      !owner.matches_prefix(input.route_witness)) return std::nullopt;
  execution_flow::DurablePairRecovery pair(input.pair_path,std::nullopt,
      execution_flow::PairOpenMode::InspectExistingReadOnly);
  execution_flow::DurableInternalPairRouteV1 internal_route(
      input.internal_route_path,
      execution_flow::InternalPairRouteOpenModeV1::RecoverExisting);
  if (!pair.healthy() || !internal_route.healthy() || !pair.checkpointed())
    return std::nullopt;
  const bool shared_source=pair.version()==1;
  const std::size_t required_sources=shared_source ? 2 : 3;
  if (sources.size()!=required_sources || manifest.required().size()!=required_sources ||
      registry.sources().size()!=required_sources) return std::nullopt;
  const auto& binding=pair.binding();
  const auto& admitted=binding.admitted;
  if (admitted.proposal.tenant_id!=plan.tenant_id ||
      !((admitted.buy_order_id==plan.order_id &&
         admitted.buy_revision==plan.order_revision) ||
        (admitted.sell_order_id==plan.order_id &&
         admitted.sell_revision==plan.order_revision)))
    return std::nullopt;
  std::optional<CrossingMigrationHandoffV1> migration;
  std::optional<execution_flow::LegacyPairMigrationRecordV1> record;
  std::optional<execution_flow::LegacyPairQuarantineReaderV1> inventory;
  if (!pair.route_binding()) {
    if (!risk.legacy_migration_enabled()) return std::nullopt;
    const auto record_path=execution_flow::legacy_pair_migration_record_path(
        risk.legacy_migration_directory(),plan.tenant_id,binding.command_id);
    const auto& inventory_path=risk.legacy_quarantine_inventory_path();
    const auto inventory_cut=CrossingHoldHandoffV1::capture_file_cut(inventory_path);
    const auto record_cut=CrossingHoldHandoffV1::capture_file_cut(record_path);
    if (!inventory_cut || !record_cut) return std::nullopt;
    auto recovered=execution_flow::recover_legacy_pair_migration(
        risk.legacy_migration_directory(),plan.tenant_id,binding.command_id);
    if (!recovered.record) return std::nullopt;
    record=std::move(recovered.record);
    inventory.emplace(inventory_path);
    migration=CrossingMigrationHandoffV1{
        pair.version(),inventory_path,record_path,*inventory_cut,*record_cut};
  }
  const auto& scoped=record ? record->archived_route.scoped : *pair.scoped_binding();
  const auto* buy=find_source(sources,binding.buy_event,scoped.buy_epoch);
  const auto* sell=find_source(sources,binding.sell_event,scoped.sell_epoch);
  if (!buy || !sell || (buy==sell)!=shared_source)
    return std::nullopt;
  const auto verify_pair=[&] {
    return record ? execution_flow::verifies_legacy_pair_migration(
        *record,pair,*inventory,oms,*buy,*sell,registry,internal_route) &&
          CrossingHoldHandoffV1::verify_migration(*migration)
      : pair.verifies_checkpoint(oms,*buy,*sell,registry,internal_route);
  };
  if (!verify_pair()) return std::nullopt;
  const execution::ExecutionIngressJournal* external=nullptr;
  for (const auto& source:sources) {
    if (source && same_stream(source->stream(),input.external_stream)) {
      if (external) return std::nullopt;
      external=source.get();
    }
  }
  if (!external || external==buy || external==sell ||
      !external->path_identity_matches()) return std::nullopt;
  const std::array<std::filesystem::path,8> paths{
      oms.path(),risk.path(),registry.path(),manifest.path(),pair.path(),
      internal_route.path(),buy->path(),sell->path()};
  CrossingHoldHandoffPayloadV1 payload{};
  payload.plan_id=plan.plan_id; payload.tenant=plan.tenant_id;
  payload.reservation=plan.reservation_id; payload.route_kind=2;
  payload.risk_token=plan.risk_token; payload.order_id=plan.order_id;
  payload.order_revision=plan.order_revision; payload.lots=plan.lots;
  payload.side=static_cast<std::uint64_t>(plan.side);
  payload.price_ticks=std::bit_cast<std::uint64_t>(plan.limit_price_ticks);
  payload.venue_session=plan.expected_venue_session_id;
  payload.account=plan.account_id; payload.venue=plan.venue_id;
  payload.instrument=plan.instrument_id;
  payload.external_stream={input.external_stream.tenant_id,
      input.external_stream.producer_id,input.external_stream.partition_key,
      input.external_stream.epoch};
  payload.route_owner=owner_fields(owner,input.route_witness);
  for (std::size_t i=0;i<paths.size();++i) {
    const auto cut=CrossingHoldHandoffV1::capture_file_cut(paths[i]);
    if (!cut) return std::nullopt;
    payload.cuts[i]=*cut;
  }
  if (!verify_pair() || !owner.matches_prefix(input.route_witness)) return std::nullopt;
  payload.migration=std::move(migration);
  return payload;
}

bool CrossingGro2RouteOutboxV1::verifies_ready(
    const CrossingGro2RouteInputV1& input,
    const oms::DurableReservationLedger& oms,
    const risk::DurableQuantityRiskLedgerV1& risk,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    const CrossingRouteOwnerV1& owner) const {
  if (!healthy()) return false;
  const auto ready=wal_.ready(input.plan_id);
  if (!ready || ready->version!=kGro2CrossingProofVersion ||
      wal_.unknown(input.plan_id)!=false) return false;
  const auto plan=decode_plan(*ready);
  const RoutePlanV1 expected{input.plan_id,input.intent.intent_id,
      input.intent.tenant_id,input.intent.account_id,input.order_id,
      input.order_revision,input.reservation_id,input.intent.venue_id,
      input.intent.instrument_id,input.intent.open_quantity_lots,
      input.admission.token,input.intent.side,input.intent.limit_price_ticks,
      input.expected_venue_session_id};
  if (!plan || *plan!=expected ||
      !RoutePlannerV1::verifies_bound(*plan,input.intent,input.admission,
          risk,oms,manifest,registry,sources,oms::ExternalRouteKindV1::Gro2))
    return false;
  const auto payload=capture_payload(input,*plan,oms,risk,manifest,registry,
      sources,owner);
  if (!payload) return false;
  const auto witness=handoff_witness(*ready);
  const auto retained=CrossingHoldHandoffV1::read(
      crossing_hold_handoff_path_v1(path_,input.plan_id),witness);
  return retained && CrossingHoldHandoffV1::matches_request(*retained,*payload) &&
      ready_record(*plan,input.external_stream,witness).fields==ready->fields;
}

Gro2ReadyStatusV1 CrossingGro2RouteOutboxV1::enqueue_ready(
    const CrossingGro2RouteInputV1& input,
    risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    const CrossingRouteOwnerV1& owner) {
  if (runtime::HotPathIoScopeV1::active())
    return Gro2ReadyStatusV1::Unavailable;
  if (!healthy()) return Gro2ReadyStatusV1::IoError;
  if (const auto old=wal_.ready(input.plan_id)) {
    if (wal_.unknown(input.plan_id)==true)
      return Gro2ReadyStatusV1::AlreadyUnknown;
    return old->version==kGro2CrossingProofVersion &&
        verifies_ready(input,oms,risk,manifest,registry,sources,owner)
        ? Gro2ReadyStatusV1::Replay : Gro2ReadyStatusV1::Conflict;
  }
  if (!input.expected_venue_session_id ||
      input.external_stream.tenant_id!=input.intent.tenant_id ||
      input.route_witness.kind!=CrossingRouteKindV1::Gro2 ||
      !owner.matches_prefix(input.route_witness))
    return Gro2ReadyStatusV1::Unavailable;
  auto planned=RoutePlannerV1::plan(input.plan_id,input.intent,input.admission,
      risk,oms,manifest,registry,sources,input.order_id,input.order_revision,
      input.reservation_id,oms::ExternalRouteKindV1::Gro2);
  if (!planned) return Gro2ReadyStatusV1::Unavailable;
  planned->expected_venue_session_id=input.expected_venue_session_id;
  const auto payload=capture_payload(input,*planned,oms,risk,manifest,
      registry,sources,owner);
  if (!payload) return Gro2ReadyStatusV1::Unavailable;
  const auto witness=CrossingHoldHandoffV1::publish(
      crossing_hold_handoff_path_v1(path_,input.plan_id),*payload);
  if (!witness) return Gro2ReadyStatusV1::Unavailable;
  const auto record=ready_record(*planned,input.external_stream,*witness);
  if (!encode_gro2(record)) return Gro2ReadyStatusV1::Unavailable;
  return wal_.append_ready(record);
}

Gro2ClaimStatusV1 CrossingGro2RouteOutboxV1::claim_fresh(
    const CrossingGro2RouteInputV1& input,
    risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    const CrossingRouteOwnerV1& owner,GatewayClaimQueueV1& queue) {
  if (!healthy()) return Gro2ClaimStatusV1::IoError;
  const auto state=wal_.unknown(input.plan_id);
  if (!state) return Gro2ClaimStatusV1::Missing;
  if (*state) return Gro2ClaimStatusV1::AlreadyUnknown;
  if (enqueue_ready(input,risk,oms,manifest,registry,sources,owner)!=
      Gro2ReadyStatusV1::Replay) return Gro2ClaimStatusV1::Unavailable;
  return claim_recovered(input,risk,oms,manifest,registry,sources,owner,queue);
}

Gro2ClaimStatusV1 CrossingGro2RouteOutboxV1::claim_recovered(
    const CrossingGro2RouteInputV1& input,
    const risk::DurableQuantityRiskLedgerV1& risk,
    const oms::DurableReservationLedger& oms,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    const CrossingRouteOwnerV1& owner,GatewayClaimQueueV1& queue) {
  if (runtime::HotPathIoScopeV1::active())
    return Gro2ClaimStatusV1::Unavailable;
  if (!healthy()) return Gro2ClaimStatusV1::IoError;
  const auto state=wal_.unknown(input.plan_id);
  if (!state) return Gro2ClaimStatusV1::Missing;
  if (*state) return Gro2ClaimStatusV1::AlreadyUnknown;
  if (!verifies_ready(input,oms,risk,manifest,registry,sources,owner))
    return Gro2ClaimStatusV1::Unavailable;
  const auto ready=wal_.ready(input.plan_id);
  const auto plan=ready ? decode_plan(*ready) : std::nullopt;
  if (!plan) return Gro2ClaimStatusV1::Unavailable;
  const auto reserved=queue.try_reserve(*plan);
  if (reserved==GatewayReserveStatusV1::Backpressure)
    return Gro2ClaimStatusV1::Backpressure;
  if (reserved!=GatewayReserveStatusV1::Reserved)
    return Gro2ClaimStatusV1::Unavailable;
  ScopeExit cancel{[&] { queue.cancel_reserved(); }};
  if (!verifies_ready(input,oms,risk,manifest,registry,sources,owner))
    return Gro2ClaimStatusV1::Unavailable;
  const auto written=wal_.append_unknown(input.plan_id);
  if (written!=Gro2UnknownStatusV1::Appended)
    return written==Gro2UnknownStatusV1::IoError ?
        Gro2ClaimStatusV1::IoError : Gro2ClaimStatusV1::Unavailable;
  if (!verifies_unknown(input.plan_id,oms,risk,manifest,registry,
          owner,input.pair_path,input.internal_route_path))
    return Gro2ClaimStatusV1::Unavailable;
  queue.publish_reserved();
  return Gro2ClaimStatusV1::Claimed;
}

bool CrossingGro2RouteOutboxV1::verifies_unknown(
    std::uint64_t plan_id,const oms::DurableReservationLedger& oms,
    const std::filesystem::path& risk_path,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const CrossingRouteOwnerV1& owner,
    const std::filesystem::path& pair_path,
    const std::filesystem::path& internal_route_path) const {
  if (!healthy() || !wal_.path_identity_matches() ||
      wal_.unknown(plan_id)!=true || !oms.path_identity_matches() ||
      !registry.path_identity_matches() || !manifest.matches(registry))
    return false;
  const auto ready=wal_.ready(plan_id);
  const auto plan=ready ? decode_plan(*ready) : std::nullopt;
  if (!plan) return false;
  const auto choice=oms.external_route_choice(plan->tenant_id,
      plan->reservation_id);
  if (!choice || choice->kind!=oms::ExternalRouteKindV1::Gro2 ||
      choice->plan_id!=plan_id ||
      !oms.crossing_route_progress_matches(plan->tenant_id,
          plan->reservation_id,plan->order_id,plan->order_revision,
          plan->account_id,plan->venue_id,plan->instrument_id,
          plan->side,plan->lots)) return false;
  const auto& f=ready->fields;
  const auto witness=handoff_witness(*ready);
  const auto payload=CrossingHoldHandoffV1::read(
      crossing_hold_handoff_path_v1(path_,plan_id),witness);
  if (!payload || payload->plan_id!=plan_id ||
      payload->tenant!=plan->tenant_id ||
      payload->reservation!=plan->reservation_id ||
      payload->route_kind!=2 || payload->risk_token!=plan->risk_token ||
      payload->order_id!=plan->order_id ||
      payload->order_revision!=plan->order_revision ||
      payload->lots!=plan->lots ||
      payload->side!=static_cast<std::uint64_t>(plan->side) ||
      payload->price_ticks!=std::bit_cast<std::uint64_t>(plan->limit_price_ticks) ||
      payload->venue_session!=plan->expected_venue_session_id ||
      payload->account!=plan->account_id || payload->venue!=plan->venue_id ||
      payload->instrument!=plan->instrument_id ||
      payload->external_stream!=std::array<std::uint64_t,4>{
          f[18],f[19],f[20],f[21]} ||
      payload->route_owner[4]!=2 ||
      payload->route_owner[5]!=path_hash(owner.path()) ||
      payload->route_owner[3]>std::numeric_limits<std::uint32_t>::max())
    return false;
  const CrossingRouteWitnessV1 route_witness{plan->tenant_id,
      plan->reservation_id,plan_id,CrossingRouteKindV1::Gro2,
      payload->route_owner[0],payload->route_owner[1],
      payload->route_owner[2],
      static_cast<std::uint32_t>(payload->route_owner[3])};
  if (!owner.matches_prefix(route_witness)) return false;
  const execution::IngressStreamV1 external{
      f[18],f[19],f[20],f[21]};
  const auto stream_count=std::count_if(registry.sources().begin(),
      registry.sources().end(),[&](const auto& registered) {
        if (!same_stream(registered.stream,external)) return false;
        const auto cut=CrossingHoldHandoffV1::capture_file_cut(
            registered.path);
        return cut && cut->at(0)==path_hash(registered.path) &&
            cut->at(1)==registered.device &&
            cut->at(2)==registered.inode &&
            cut->at(0)!=payload->cuts[6][0] && cut->at(0)!=payload->cuts[7][0];
      });
  const bool shared_source=payload->migration && payload->migration->pair_version==1;
  if (registry.sources().size()!=(shared_source ? 2U : 3U) ||
      manifest.required().size()!=registry.sources().size() || stream_count!=1)
    return false;
  const std::array<std::filesystem::path,6> paths{oms.path(),risk_path,
      registry.path(),manifest.path(),pair_path,internal_route_path};
  for (std::size_t i=0;i<paths.size();++i)
    if (!CrossingHoldHandoffV1::verify_file_prefix(paths[i],payload->cuts[i]))
      return false;
  return registered_cut_matches(registry,payload->cuts[6]) &&
      registered_cut_matches(registry,payload->cuts[7]) &&
      (payload->cuts[6]==payload->cuts[7])==shared_source &&
      (!payload->migration || CrossingHoldHandoffV1::verify_migration(*payload->migration));
}

bool CrossingGro2RouteOutboxV1::verifies_unknown(
    std::uint64_t plan_id,const oms::DurableReservationLedger& oms,
    const risk::DurableQuantityRiskLedgerV1& risk,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const CrossingRouteOwnerV1& owner,
    const std::filesystem::path& pair_path,
    const std::filesystem::path& internal_route_path) const {
  if (!verifies_unknown(plan_id,oms,risk.path(),manifest,registry,owner,
          pair_path,internal_route_path)) return false;
  const auto ready=wal_.ready(plan_id);
  const auto plan=ready ? decode_plan(*ready) : std::nullopt;
  if (!plan || !risk.route_matches(
      plan->risk_token,plan->order_id,plan->order_revision,plan->reservation_id))
    return false;
  const auto payload=CrossingHoldHandoffV1::read(
      crossing_hold_handoff_path_v1(path_,plan_id),handoff_witness(*ready));
  return payload && (!payload->migration ||
      (risk.legacy_migration_enabled() &&
       payload->migration->inventory_path==risk.legacy_quarantine_inventory_path() &&
       payload->migration->record_path.parent_path()==risk.legacy_migration_directory() &&
       CrossingHoldHandoffV1::verify_migration(*payload->migration)));
}

bool CrossingGro2RouteOutboxV1::verifies_report(
    std::uint64_t plan_id,const execution::TradeReportV1& report,
    const execution::IngressStreamV1& source,
    const oms::DurableReservationLedger& oms,
    const std::filesystem::path& risk_path,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const CrossingRouteOwnerV1& owner,
    const std::filesystem::path& pair_path,
    const std::filesystem::path& internal_route_path) const {
  if (!verifies_unknown(plan_id,oms,risk_path,manifest,registry,owner,
          pair_path,internal_route_path) || !report.envelope.valid() ||
      !report.execution_id) return false;
  const auto ready=wal_.ready(plan_id);
  const auto plan=ready ? decode_plan(*ready) : std::nullopt;
  if (!plan) return false;
  const auto& f=ready->fields;
  const execution::IngressStreamV1 expected{f[18],f[19],f[20],f[21]};
  const auto& e=report.envelope;
  return same_stream(source,expected) &&
      e.tenant_id==expected.tenant_id &&
      e.producer_id==expected.producer_id &&
      e.partition_key==expected.partition_key &&
      e.correlation_id==plan_id && e.causation_id==plan_id &&
      report.venue_session_id==plan->expected_venue_session_id &&
      report.order_id==plan->order_id &&
      report.order_revision==plan->order_revision &&
      report.account_id==plan->account_id &&
      report.venue_id==plan->venue_id &&
      report.instrument_id==plan->instrument_id &&
      report.side==plan->side && report.quantity_lots>0 &&
      report.quantity_lots<=plan->lots && report.price_ticks>0 &&
      (plan->side==contracts::Side::Buy ?
          report.price_ticks<=plan->limit_price_ticks :
          report.price_ticks>=plan->limit_price_ticks);
}

} // namespace gtrader::ems

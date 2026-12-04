#include <gtrader/ems/durable_grc1_route_outbox_v1.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <set>
#include <sys/stat.h>
#include <thread>
#include <tuple>
#include <unistd.h>

#include <gtrader/runtime/journal_replay_v1.hpp>

namespace gtrader::ems {
void DurableGrc1RouteOutboxV1::pause_before_publish() const noexcept {
  if (entered_before_gateway_publish_)
    entered_before_gateway_publish_->store(true,std::memory_order_release);
  while (pause_before_gateway_publish_ &&
         pause_before_gateway_publish_->load(std::memory_order_acquire))
    std::this_thread::yield();
}
namespace {
std::uint64_t path_hash(const std::filesystem::path& path) {
  std::uint64_t hash=14695981039346656037ULL;
  for (const unsigned char byte:path.string()) {
    hash^=byte;
    hash*=1099511628211ULL;
  }
  return hash;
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
bool same_stream(const execution::IngressStreamV1& a,
                 const execution::IngressStreamV1& b) noexcept {
  return std::tie(a.tenant_id,a.producer_id,a.partition_key,a.epoch)==
         std::tie(b.tenant_id,b.producer_id,b.partition_key,b.epoch);
}
bool same_source_snapshot(const struct stat& before,
                          const struct stat& after) noexcept {
  if (before.st_dev!=after.st_dev || before.st_ino!=after.st_ino ||
      before.st_size!=after.st_size) return false;
#ifdef __APPLE__
  return before.st_mtimespec.tv_sec==after.st_mtimespec.tv_sec &&
      before.st_mtimespec.tv_nsec==after.st_mtimespec.tv_nsec &&
      before.st_ctimespec.tv_sec==after.st_ctimespec.tv_sec &&
      before.st_ctimespec.tv_nsec==after.st_ctimespec.tv_nsec;
#else
  return before.st_mtim.tv_sec==after.st_mtim.tv_sec &&
      before.st_mtim.tv_nsec==after.st_mtim.tv_nsec &&
      before.st_ctim.tv_sec==after.st_ctim.tv_sec &&
      before.st_ctim.tv_nsec==after.st_ctim.tv_nsec;
#endif
}
bool source_prefix_matches_disk(
    const execution_flow::RegisteredIngressSourceV1& source,
    const execution::AsyncIngressSourceCutV1& cut) noexcept {
  if (source.device!=cut.file.device || source.inode!=cut.file.inode ||
      !cut.prefix.sequence || !cut.prefix.byte_size ||
      cut.prefix.byte_size>static_cast<std::uint64_t>(
          std::numeric_limits<off_t>::max())) return false;
  const int fd=::open(source.path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
  if (fd<0) return false;
  struct stat before{},after{},named_before{},named_after{};
  bool ok=::fstat(fd,&before)==0 && before.st_size>=0 &&
      static_cast<std::uint64_t>(before.st_dev)==cut.file.device &&
      static_cast<std::uint64_t>(before.st_ino)==cut.file.inode &&
      static_cast<std::uint64_t>(before.st_size)>=cut.prefix.byte_size &&
      ::lstat(source.path.c_str(),&named_before)==0 &&
      S_ISREG(named_before.st_mode) && named_before.st_dev==before.st_dev &&
      named_before.st_ino==before.st_ino;
  runtime::JournalCrc32V1 crc;
  std::array<std::uint8_t,4096> bytes{};
  std::uint64_t at{};
  while (ok && at<cut.prefix.byte_size) {
    const auto wanted=static_cast<std::size_t>(std::min<std::uint64_t>(
        bytes.size(),cut.prefix.byte_size-at));
    const auto count=::pread(fd,bytes.data(),wanted,static_cast<off_t>(at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) { ok=false; break; }
    crc.update({bytes.data(),static_cast<std::size_t>(count)});
    at+=static_cast<std::uint64_t>(count);
  }
  ok=ok && crc.value()==cut.prefix.crc32 && ::fstat(fd,&after)==0 &&
      same_source_snapshot(before,after) &&
      ::lstat(source.path.c_str(),&named_after)==0 &&
      S_ISREG(named_after.st_mode) && named_after.st_dev==after.st_dev &&
      named_after.st_ino==after.st_ino;
  ::close(fd);
  return ok;
}
bool same_raw_cut(const execution::IngressUnclassifiedRawCutV1& a,
                  const execution::IngressUnclassifiedRawCutV1& b) noexcept {
  return same_stream(a.stream,b.stream) &&
      std::tie(a.file.device,a.file.inode,a.event_id,a.sequence,
               a.byte_size,a.prefix_crc32,a.frame_crc32)==
      std::tie(b.file.device,b.file.inode,b.event_id,b.sequence,
               b.byte_size,b.prefix_crc32,b.frame_crc32);
}
std::array<std::uint64_t,18> report_fields(
    const execution::TradeReportV1& report) noexcept {
  const auto& e=report.envelope;
  return {e.event_id,e.tenant_id,e.partition_key,e.producer_id,
      e.producer_sequence,e.correlation_id,e.causation_id,e.schema_version,
      report.execution_id,report.order_id,report.order_revision,
      report.account_id,report.venue_session_id,report.venue_id,
      report.instrument_id,static_cast<std::uint64_t>(report.side),
      report.quantity_lots,std::bit_cast<std::uint64_t>(report.price_ticks)};
}
std::optional<std::vector<std::uint8_t>> authority_bytes(
    const Gro2RecordV1& ready,const execution::TradeReportV1& report) {
  const auto frame=encode_gro2(ready);
  if (!frame) return std::nullopt;
  std::vector<std::uint8_t> bytes;
  bytes.reserve(4+frame->size()+18*8);
  bytes.insert(bytes.end(),{'G','R','W','1'});
  bytes.insert(bytes.end(),frame->begin(),frame->end());
  for (const auto value:report_fields(report))
    for (int shift=56;shift>=0;shift-=8)
      bytes.push_back(static_cast<std::uint8_t>(value>>shift));
  return bytes;
}
std::optional<Gro2RecordV1> authority_ready(
    const execution::IngressReconciliationWitnessV1& witness,
    const execution::TradeReportV1& report) {
  constexpr std::size_t kSize=4+Gro2FrameV1{}.size()+18*8;
  if (witness.version!=1 || witness.authority_bytes.size()!=kSize ||
      !std::equal(witness.authority_bytes.begin(),
          witness.authority_bytes.begin()+4,"GRW1"))
    return std::nullopt;
  const auto frame=std::span<const std::uint8_t>(
      witness.authority_bytes.data()+4,Gro2FrameV1{}.size());
  const auto ready=decode_gro2(frame);
  if (!ready || ready->kind!=Gro2KindV1::Ready || ready->version!=2)
    return std::nullopt;
  return authority_bytes(*ready,report)==witness.authority_bytes ?
      ready : std::nullopt;
}
bool matches_raw_report_plan(const execution::TradeReportV1& report,
                             const RoutePlanV1& plan) noexcept {
  return report.envelope.valid() && report.execution_id &&
      report.order_id && report.order_revision && report.account_id &&
      report.venue_session_id && report.venue_id &&
      report.instrument_id && plan.plan_id &&
      plan.expected_venue_session_id &&
      plan.risk_token && plan.reservation_id && plan.lots &&
      plan.limit_price_ticks>0 &&
      report.envelope.correlation_id==plan.plan_id &&
      report.envelope.tenant_id==plan.tenant_id &&
      report.account_id==plan.account_id &&
      report.order_id==plan.order_id &&
      report.order_revision==plan.order_revision &&
      report.venue_id==plan.venue_id &&
      report.venue_session_id==plan.expected_venue_session_id &&
      report.instrument_id==plan.instrument_id &&
      report.side==plan.side && report.quantity_lots &&
      report.quantity_lots<=plan.lots && report.price_ticks>0 &&
      ((plan.side==contracts::Side::Buy &&
        report.price_ticks<=plan.limit_price_ticks) ||
       (plan.side==contracts::Side::Sell &&
        report.price_ticks>=plan.limit_price_ticks));
}
bool sources_ready(
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources) {
  if (!manifest.healthy() || !registry.healthy() ||
      !registry.path_identity_matches() || !manifest.matches(registry) ||
      sources.size()!=manifest.required().size()) return false;
  std::set<std::tuple<std::uint64_t,std::uint64_t,
                      std::uint64_t,std::uint64_t>> seen;
  for (const auto& source:sources) {
    if (!source || !source->validated_empty_source_cut()) return false;
    const auto stream=source->stream();
    if (!seen.emplace(stream.tenant_id,stream.producer_id,
                      stream.partition_key,stream.epoch).second)
      return false;
    const auto found=std::find_if(registry.sources().begin(),
        registry.sources().end(),[&](const auto& registered) {
          return same_stream(registered.stream,stream) &&
                 registered.path==source->path();
        });
    const auto identity=source->file_identity();
    if (found==registry.sources().end() || !identity ||
        identity->device!=found->device ||
        identity->inode!=found->inode) return false;
  }
  return true;
}
bool reference_matches(
    const market_reference::MarketReferenceCutV1& reference,
    const strategy_sim::DurableCandidateReceiptV1& candidate,
    const contracts::ExecutionIntentV1& intent) {
  const auto& received=candidate.reference_cut;
  const auto& value=reference.reference;
  return received.path==reference.path &&
      received.device==reference.device &&
      received.inode==reference.inode &&
      received.byte_length==reference.byte_length &&
      received.prefix_crc==reference.prefix_crc &&
      received.publication_sequence==reference.publication_sequence &&
      value.valid() && value.book.tenant_id==intent.tenant_id &&
      value.book.account_id==intent.account_id &&
      value.book.book_id==intent.book_id &&
      value.instrument.venue_id==intent.venue_id &&
      value.instrument.instrument_id==intent.instrument_id;
}
template<class Receipt>
bool cut_matches_route(const Receipt& cut) noexcept {
  const auto& command=cut.command();
  const auto& intent=command.intent;
  const auto& admission=cut.admission();
  const auto& hold=cut.hold();
  return cut.ack().prepared_status==trading_sim::RiskOmsStatusV1::Ready &&
      cut.ack().prospective_token==admission.token &&
      admission.command_id==command.risk_command_id &&
      same_intent(admission.intent,intent) &&
      hold.route==oms::Route::External &&
      hold.order==command.order_id &&
      hold.revision==command.order_revision &&
      hold.lots==intent.open_quantity_lots &&
      !hold.cancel_pending && !hold.cancel_confirmed &&
      intent.risk_admission_token==0;
}
template<class F>
struct ScopeExit {
  F action;
  ~ScopeExit() { action(); }
};
template<class Receipt>
std::optional<Gro2RecordV1> validated_record(
    const std::filesystem::path& grc1_path,std::uint64_t plan_id,
    const Receipt& cut,
    const market_reference::TrustedMarketReferenceCutV1& reference,
    const strategy_sim::DurableQuoteDecisionV1& decisions,
    const strategy_sim::DurableCandidateReceiptV1& candidate,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    std::uint64_t expected_venue_session_id) {
  const auto& command=cut.command();
  const auto& intent=command.intent;
  const auto& ack=cut.ack();
  const auto& ref=reference.evidence();
  if (!plan_id || !cut_matches_route(cut) ||
      !same_intent(candidate.intent,intent) ||
      !reference_matches(ref,candidate,intent) ||
      !trading_sim::verify_grc1_durable_cut(grc1_path,ack,command) ||
      !decisions.verifies_candidate(candidate) ||
      !market_reference::DurableMarketReferenceV1::verify_current(reference) ||
      !sources_ready(manifest,registry,sources))
    return std::nullopt;
  const auto registry_cut=registry.capture_cut();
  if (!registry_cut ||
      !registry.verify_cut(*registry_cut,
          execution_flow::SourceCutMatchMode::Exact))
    return std::nullopt;
  const auto manifest_file=manifest.file_identity();
  Gro2RecordV1 record;
  record.version=expected_venue_session_id ? 2 : 1;
  auto& f=record.fields;
  f[0]=plan_id; f[1]=intent.intent_id; f[2]=intent.tenant_id;
  f[3]=intent.account_id; f[4]=command.order_id;
  f[5]=command.order_revision; f[6]=command.reservation_id;
  f[7]=intent.venue_id; f[8]=intent.instrument_id;
  f[9]=intent.open_quantity_lots; f[10]=cut.admission().token;
  f[11]=static_cast<std::uint8_t>(intent.side);
  f[12]=std::bit_cast<std::uint64_t>(intent.limit_price_ticks);
  f[13]=ack.identity.partition; f[14]=ack.identity.epoch;
  f[15]=ack.identity.preload_fingerprint; f[16]=ack.sequence;
  f[17]=ack.byte_cut; f[18]=ack.device; f[19]=ack.inode;
  f[20]=ack.frame_crc; f[21]=ack.prefix_crc;
  f[22]=command.risk_command_id; f[23]=command.oms_command_id;
  f[24]=candidate.device; f[25]=candidate.inode;
  f[26]=candidate.record_index; f[27]=candidate.frame_crc;
  f[28]=strategy_sim::candidate_receipt_fingerprint(candidate);
  f[29]=ref.publication_sequence; f[30]=ref.device;
  f[31]=ref.inode; f[32]=ref.byte_length; f[33]=ref.prefix_crc;
  f[34]=manifest.generation(); f[35]=manifest_file.first;
  f[36]=manifest_file.second; f[37]=registry_cut->device;
  f[38]=registry_cut->inode; f[39]=registry_cut->byte_size;
  f[40]=registry_cut->prefix_crc32;
  f[41]=path_hash(grc1_path); f[42]=path_hash(candidate.path);
  f[43]=path_hash(ref.path); f[44]=path_hash(manifest.path());
  f[45]=path_hash(registry.path());
  f[46]=expected_venue_session_id;
  if (!trading_sim::verify_grc1_durable_cut(grc1_path,ack,command) ||
      !decisions.verifies_candidate(candidate) ||
      !market_reference::DurableMarketReferenceV1::verify_current(reference) ||
      !registry.verify_cut(*registry_cut,
          execution_flow::SourceCutMatchMode::Exact) ||
      !sources_ready(manifest,registry,sources))
    return std::nullopt;
  return record;
}
} // namespace

Gro2ReadyStatusV1 DurableGrc1RouteOutboxV1::enqueue_ready(
    std::uint64_t plan_id,
    const trading_sim::VerifiedRiskOmsCutV1& cut,
    const market_reference::TrustedMarketReferenceCutV1& reference,
    const strategy_sim::DurableQuoteDecisionV1& decisions,
    const strategy_sim::DurableCandidateReceiptV1& candidate,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    std::uint64_t expected_venue_session_id) {
  if (!wal_.healthy()) return Gro2ReadyStatusV1::Unavailable;
  const auto record=validated_record(grc1_path_,plan_id,cut,reference,
      decisions,candidate,manifest,registry,sources,expected_venue_session_id);
  return record ? wal_.append_ready(*record) :
                  Gro2ReadyStatusV1::Unavailable;
}

Gro2ClaimStatusV1 DurableGrc1RouteOutboxV1::claim_fresh(
    std::uint64_t plan_id,
    const trading_sim::VerifiedRiskOmsCutV1& cut,
    const market_reference::TrustedMarketReferenceCutV1& reference,
    const strategy_sim::DurableQuoteDecisionV1& decisions,
    const strategy_sim::DurableCandidateReceiptV1& candidate,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    const trading_sim::CommitGateV1& gate,
    GatewayClaimQueueV1& gateway_queue,
    std::uint64_t expected_venue_session_id) {
  if (!wal_.healthy()) return Gro2ClaimStatusV1::IoError;
  const auto state=wal_.unknown(plan_id);
  if (!state) return Gro2ClaimStatusV1::Missing;
  if (*state) return Gro2ClaimStatusV1::AlreadyUnknown;
  auto lease=gate.try_route_claim(cut);
  if (!lease) return Gro2ClaimStatusV1::Unavailable;
  if (!gate.operational_for(cut) ||
      enqueue_ready(plan_id,cut,reference,decisions,candidate,manifest,
                    registry,sources,expected_venue_session_id)!=
          Gro2ReadyStatusV1::Replay)
    return Gro2ClaimStatusV1::Unavailable;
  const auto& command=cut.command();
  const auto& intent=command.intent;
  const RoutePlanV1 plan{plan_id,intent.intent_id,intent.tenant_id,
      intent.account_id,command.order_id,command.order_revision,
      command.reservation_id,intent.venue_id,intent.instrument_id,
      intent.open_quantity_lots,cut.admission().token,intent.side,
      intent.limit_price_ticks,expected_venue_session_id};
  const auto reserved=gateway_queue.try_reserve(plan);
  if (reserved==GatewayReserveStatusV1::Backpressure)
    return Gro2ClaimStatusV1::Backpressure;
  if (reserved==GatewayReserveStatusV1::ConsumerUnavailable)
    return Gro2ClaimStatusV1::Unavailable;
  if (reserved!=GatewayReserveStatusV1::Reserved)
    return Gro2ClaimStatusV1::Unavailable;
  ScopeExit cancel{[&] { gateway_queue.cancel_reserved(); }};
  if (!gate.operational_for(cut) ||
      enqueue_ready(plan_id,cut,reference,decisions,candidate,manifest,
                    registry,sources,expected_venue_session_id)!=
          Gro2ReadyStatusV1::Replay) {
    return Gro2ClaimStatusV1::Unavailable;
  }
  const auto written=wal_.append_unknown(plan_id);
  if (written!=Gro2UnknownStatusV1::Appended) {
    return written==Gro2UnknownStatusV1::IoError ?
        Gro2ClaimStatusV1::IoError : Gro2ClaimStatusV1::Unavailable;
  }
  const auto expected=validated_record(grc1_path_,plan_id,cut,reference,
      decisions,candidate,manifest,registry,sources,expected_venue_session_id);
  const auto persisted=wal_.ready(plan_id);
  if (!gate.operational_for(cut) || !expected || !persisted ||
      expected->version!=persisted->version ||
      expected->fields!=persisted->fields ||
      wal_.unknown(plan_id)!=true) {
    return Gro2ClaimStatusV1::Unavailable;
  }
  pause_before_publish();
  gateway_queue.publish_reserved();
  return Gro2ClaimStatusV1::Claimed;
}

Gro2ClaimStatusV1 DurableGrc1RouteOutboxV1::claim_recovered(
    std::uint64_t plan_id,
    const trading_sim::ReplayedRiskOmsReceiptV1& receipt,
    const market_reference::TrustedMarketReferenceCutV1& reference,
    const strategy_sim::DurableQuoteDecisionV1& decisions,
    const strategy_sim::DurableCandidateReceiptV1& candidate,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution_flow::OpenedIngressSourcesV1& sources,
    const trading_sim::CommitGateV1& gate,
    GatewayClaimQueueV1& gateway_queue,
    std::uint64_t expected_venue_session_id) {
  if (!wal_.healthy()) return Gro2ClaimStatusV1::IoError;
  const auto state=wal_.unknown(plan_id);
  if (!state) return Gro2ClaimStatusV1::Missing;
  if (*state) return Gro2ClaimStatusV1::AlreadyUnknown;
  auto lease=gate.try_route_claim(receipt);
  if (!lease) return Gro2ClaimStatusV1::Unavailable;
  const auto matches_ready=[&] {
    const auto expected=validated_record(grc1_path_,plan_id,receipt,
        reference,decisions,candidate,manifest,registry,sources,
        expected_venue_session_id);
    const auto persisted=wal_.ready(plan_id);
    return gate.operational_for(receipt) && expected && persisted &&
        expected->version==persisted->version &&
        expected->fields==persisted->fields &&
        wal_.unknown(plan_id)==false;
  };
  if (!matches_ready()) return Gro2ClaimStatusV1::Unavailable;
  const auto& command=receipt.command();
  const auto& intent=command.intent;
  const RoutePlanV1 plan{plan_id,intent.intent_id,intent.tenant_id,
      intent.account_id,command.order_id,command.order_revision,
      command.reservation_id,intent.venue_id,intent.instrument_id,
      intent.open_quantity_lots,receipt.admission().token,intent.side,
      intent.limit_price_ticks,expected_venue_session_id};
  const auto reserved=gateway_queue.try_reserve(plan);
  if (reserved==GatewayReserveStatusV1::Backpressure)
    return Gro2ClaimStatusV1::Backpressure;
  if (reserved!=GatewayReserveStatusV1::Reserved)
    return Gro2ClaimStatusV1::Unavailable;
  ScopeExit cancel{[&] { gateway_queue.cancel_reserved(); }};
  if (!matches_ready()) {
    return Gro2ClaimStatusV1::Unavailable;
  }
  const auto written=wal_.append_unknown(plan_id);
  if (written!=Gro2UnknownStatusV1::Appended) {
    return written==Gro2UnknownStatusV1::IoError ?
        Gro2ClaimStatusV1::IoError : Gro2ClaimStatusV1::Unavailable;
  }
  const auto expected=validated_record(grc1_path_,plan_id,receipt,
      reference,decisions,candidate,manifest,registry,sources,
      expected_venue_session_id);
  const auto persisted=wal_.ready(plan_id);
  if (!gate.operational_for(receipt) || !expected || !persisted ||
      expected->version!=persisted->version ||
      expected->fields!=persisted->fields ||
      wal_.unknown(plan_id)!=true) {
    return Gro2ClaimStatusV1::Unavailable;
  }
  pause_before_publish();
  gateway_queue.publish_reserved();
  return Gro2ClaimStatusV1::Claimed;
}

std::optional<RoutePlanV1>
DurableGrc1RouteOutboxV1::session_bound_unknown_plan(
    std::uint64_t plan_id) const {
  if (wal_.unknown(plan_id)!=true) return std::nullopt;
  const auto ready=wal_.ready(plan_id);
  if (!ready || ready->version!=2 || !ready->fields[46])
    return std::nullopt;
  const auto& f=ready->fields;
  return RoutePlanV1{f[0],f[1],f[2],f[3],f[4],f[5],f[6],f[7],f[8],
      f[9],f[10],static_cast<contracts::Side>(f[11]),
      std::bit_cast<std::int64_t>(f[12]),f[46]};
}

std::optional<RoutePlanV1>
DurableGrc1RouteOutboxV1::session_bound_unknown_plan_for_source(
    std::uint64_t plan_id,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    const execution::AsyncIngressSourceCutV1& source) const {
  const auto ready=wal_.ready(plan_id);
  const auto plan=session_bound_unknown_plan(plan_id);
  if (!ready || !plan || ready->version!=2 ||
      ready->fields[0]!=plan_id ||
      !source.stream.tenant_id || !source.stream.producer_id ||
      !source.stream.partition_key || !source.stream.epoch ||
      !source.file.device || !source.file.inode ||
      !source.prefix.sequence || !source.prefix.byte_size ||
      !manifest.healthy() || !registry.healthy() ||
      !registry.path_identity_matches() ||
      manifest.required().size()!=1 || registry.sources().size()!=1 ||
      !manifest.matches(registry)) return std::nullopt;
  const auto& f=ready->fields;
  const auto manifest_file=manifest.file_identity();
  const auto& registered=registry.sources().front();
  const auto& required=manifest.required().front();
  // GRC1's command partition and the Ingress producer partition are
  // independent; the manifest and registry bind the latter.
  if (f[2]!=source.stream.tenant_id ||
      f[34]!=manifest.generation() ||
      f[35]!=manifest_file.first || f[36]!=manifest_file.second ||
      f[44]!=path_hash(manifest.path()) ||
      f[45]!=path_hash(registry.path()) ||
      !same_stream(registered.stream,source.stream) ||
      !same_stream(required,source.stream) ||
      registered.device!=source.file.device ||
      registered.inode!=source.file.inode ||
      !source_prefix_matches_disk(registered,source)) return std::nullopt;
  const auto cut=registry.capture_cut();
  if (!cut || cut->version!=1 ||
      f[37]!=cut->device || f[38]!=cut->inode ||
      f[39]!=cut->byte_size || f[40]!=cut->prefix_crc32 ||
      !registry.verify_cut(*cut,
          execution_flow::SourceCutMatchMode::Exact) ||
      !manifest.matches(registry) ||
      wal_.unknown(plan_id)!=true) return std::nullopt;
  const auto current=wal_.ready(plan_id);
  if (!current || current->version!=ready->version ||
      current->fields!=ready->fields) return std::nullopt;
  return plan;
}

std::optional<RoutePlanV1>
DurableGrc1RouteOutboxV1::session_bound_unknown_plan_for_raw(
    const execution::ExecutionIngressJournal& ingress,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry) const {
  const auto report=ingress.unclassified_raw_report();
  const auto raw=ingress.validated_unclassified_raw_cut();
  if (!report || !raw || !raw->file.device || !raw->file.inode ||
      !raw->event_id || !raw->sequence || !raw->byte_size ||
      !same_stream(raw->stream,ingress.stream()) ||
      raw->event_id!=report->envelope.event_id ||
      raw->sequence!=report->envelope.producer_sequence ||
      raw->stream.tenant_id!=report->envelope.tenant_id ||
      raw->stream.producer_id!=report->envelope.producer_id ||
      raw->stream.partition_key!=report->envelope.partition_key ||
      !manifest.healthy() || !registry.healthy() ||
      !registry.path_identity_matches() ||
      manifest.required().size()!=1 || registry.sources().size()!=1 ||
      !manifest.matches(registry)) return std::nullopt;
  const auto plan_id=report->envelope.correlation_id;
  const auto ready=wal_.ready(plan_id);
  const auto plan=session_bound_unknown_plan(plan_id);
  if (!ready || !plan || ready->version!=2 ||
      ready->fields[0]!=plan_id ||
      !matches_raw_report_plan(*report,*plan)) return std::nullopt;
  const auto& f=ready->fields;
  const auto manifest_file=manifest.file_identity();
  const auto& registered=registry.sources().front();
  if (f[2]!=raw->stream.tenant_id ||
      f[34]!=manifest.generation() ||
      f[35]!=manifest_file.first || f[36]!=manifest_file.second ||
      f[44]!=path_hash(manifest.path()) ||
      f[45]!=path_hash(registry.path()) ||
      !same_stream(manifest.required().front(),raw->stream) ||
      !same_stream(registered.stream,raw->stream) ||
      registered.path!=ingress.path() ||
      registered.device!=raw->file.device ||
      registered.inode!=raw->file.inode) return std::nullopt;
  const auto cut=registry.capture_cut();
  if (!cut || cut->version!=1 ||
      f[37]!=cut->device || f[38]!=cut->inode ||
      f[39]!=cut->byte_size || f[40]!=cut->prefix_crc32 ||
      !registry.verify_cut(*cut,
          execution_flow::SourceCutMatchMode::Exact) ||
      !manifest.matches(registry) ||
      wal_.unknown(plan_id)!=true) return std::nullopt;
  const auto current=wal_.ready(plan_id);
  const auto current_raw=ingress.validated_unclassified_raw_cut();
  if (!current || current->version!=ready->version ||
      current->fields!=ready->fields || !current_raw ||
      !same_raw_cut(*raw,*current_raw)) return std::nullopt;
  return plan;
}

std::optional<execution::IngressReconciliationWitnessV1>
DurableGrc1RouteOutboxV1::reconciliation_witness_for_raw(
    const execution::ExecutionIngressJournal& ingress,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry) const {
  const auto plan=session_bound_unknown_plan_for_raw(
      ingress,manifest,registry);
  const auto report=ingress.unclassified_raw_report();
  const auto raw=ingress.validated_unclassified_raw_cut();
  if (!plan || !report || !raw ||
      plan->plan_id!=report->envelope.correlation_id) return std::nullopt;
  const auto ready=wal_.ready(plan->plan_id);
  if (!ready || ready->kind!=Gro2KindV1::Ready || ready->version!=2)
    return std::nullopt;
  const auto bytes=authority_bytes(*ready,*report);
  if (!bytes) return std::nullopt;
  execution::IngressReconciliationWitnessV1 witness{1,*raw,*bytes};
  const auto current_raw=ingress.validated_unclassified_raw_cut();
  if (!current_raw || !same_raw_cut(*raw,*current_raw) ||
      !verifies_reconciliation_witness(*report,witness,ingress.path(),
          manifest,registry)) return std::nullopt;
  return witness;
}

bool DurableGrc1RouteOutboxV1::verifies_reconciliation_witness(
    const execution::TradeReportV1& report,
    const execution::IngressReconciliationWitnessV1& witness,
    const std::filesystem::path& ingress_path,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry) const {
  return static_cast<bool>(verify_reconciliation_authority(
      report,witness,ingress_path,manifest,registry));
}

execution::IngressReconciliationVerificationV1
DurableGrc1RouteOutboxV1::verify_reconciliation_authority(
    const execution::TradeReportV1& report,
    const execution::IngressReconciliationWitnessV1& witness,
    const std::filesystem::path& ingress_path,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry) const {
  const auto expected=authority_ready(witness,report);
  const auto plan_id=report.envelope.correlation_id;
  const auto ready=wal_.ready(plan_id);
  const auto plan=session_bound_unknown_plan(plan_id);
  const auto& raw=witness.raw;
  struct stat named{};
  if (!expected || !ready || !plan ||
      ready->kind!=Gro2KindV1::Ready || ready->version!=2 ||
      ready->fields!=expected->fields ||
      !wal_.healthy() || !wal_.path_identity_matches() ||
      !matches_raw_report_plan(report,*plan) ||
      raw.stream.tenant_id!=report.envelope.tenant_id ||
      raw.stream.producer_id!=report.envelope.producer_id ||
      raw.stream.partition_key!=report.envelope.partition_key ||
      !raw.stream.epoch || !raw.file.device || !raw.file.inode ||
      raw.event_id!=report.envelope.event_id ||
      raw.sequence!=report.envelope.producer_sequence ||
      !raw.byte_size ||
      ::lstat(ingress_path.c_str(),&named)!=0 ||
      !S_ISREG(named.st_mode) ||
      static_cast<std::uint64_t>(named.st_dev)!=raw.file.device ||
      static_cast<std::uint64_t>(named.st_ino)!=raw.file.inode ||
      !manifest.healthy() || !registry.healthy() ||
      !registry.path_identity_matches() ||
      manifest.required().size()!=1 || registry.sources().size()!=1 ||
      !manifest.matches(registry)) return false;
  const auto& f=ready->fields;
  const auto manifest_file=manifest.file_identity();
  const auto& registered=registry.sources().front();
  if (f[0]!=plan_id || f[2]!=raw.stream.tenant_id ||
      f[34]!=manifest.generation() ||
      f[35]!=manifest_file.first || f[36]!=manifest_file.second ||
      f[44]!=path_hash(manifest.path()) ||
      f[45]!=path_hash(registry.path()) ||
      !same_stream(manifest.required().front(),raw.stream) ||
      !same_stream(registered.stream,raw.stream) ||
      registered.path!=ingress_path ||
      registered.device!=raw.file.device ||
      registered.inode!=raw.file.inode) return false;
  const auto cut=registry.capture_cut();
  if (!cut || cut->version!=1 ||
      f[37]!=cut->device || f[38]!=cut->inode ||
      f[39]!=cut->byte_size || f[40]!=cut->prefix_crc32 ||
      !registry.verify_cut(*cut,
          execution_flow::SourceCutMatchMode::Exact) ||
      !manifest.matches(registry) ||
      wal_.unknown(plan_id)!=true) return false;
  const auto current=wal_.ready(plan_id);
  if (!current || current->kind!=ready->kind ||
      current->version!=ready->version ||
      current->fields!=ready->fields ||
      !wal_.healthy() || !wal_.path_identity_matches()) return false;
  return execution::IngressReconciliationVerificationV1::
      for_external_reservation(plan->reservation_id);
}

} // namespace gtrader::ems

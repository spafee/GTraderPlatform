#include <gtrader/execution_projection/grc2_route_outbox_v1.hpp>
#include <gtrader/runtime/retirement_publication_fence.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <thread>
#include <tuple>
#include <unistd.h>

namespace gtrader::execution_projection {
namespace {
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
struct ClaimFenceMeasurement {
  using Clock=std::chrono::steady_clock;
  Clock::time_point start{Clock::now()};
  ClaimFenceMeasurement() { ++detail::grc2_acquiring_fence; }
  ~ClaimFenceMeasurement() {
    const auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start);
    detail::grc2_acquire_ns.fetch_add(static_cast<std::uint64_t>(ns.count()));
    --detail::grc2_acquiring_fence;
  }
};
#endif

std::array<std::uint64_t,24> grc2_route_command_fields(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit) noexcept {
  const auto& ack=permit.ack();
  const auto& record=ack.record;
  const auto& command=record.command;
  const auto& intent=command.intent;
  return {plan_id,intent.intent_id,intent.tenant_id,intent.account_id,
          command.order_id,command.order_revision,command.reservation_id,
          intent.venue_id,intent.instrument_id,intent.open_quantity_lots,
          permit.admission().token,static_cast<std::uint8_t>(intent.side),
          std::bit_cast<std::uint64_t>(intent.limit_price_ticks),
          record.identity.partition,record.identity.epoch,
          record.identity.preload_fingerprint,record.sequence,ack.byte_cut,
          ack.device,ack.inode,ack.frame_crc,ack.prefix_crc,
          command.risk_command_id,command.oms_command_id};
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
bool same_promoted_evidence(
    const strategy_sim::PromotedRouteEvidenceV1& a,
    const strategy_sim::PromotedRouteEvidenceV1& b) noexcept {
  const auto& x=a.decision;
  const auto& y=b.decision;
  return a.promotion_fingerprint==b.promotion_fingerprint &&
      x.path==y.path && x.device==y.device && x.inode==y.inode &&
      x.record_index==y.record_index && x.frame_crc==y.frame_crc &&
      x.reference_cut.path==y.reference_cut.path &&
      x.reference_cut.device==y.reference_cut.device &&
      x.reference_cut.inode==y.reference_cut.inode &&
      x.reference_cut.byte_length==y.reference_cut.byte_length &&
      x.reference_cut.prefix_crc==y.reference_cut.prefix_crc &&
      x.reference_cut.publication_sequence==
          y.reference_cut.publication_sequence &&
      same_intent(x.intent,y.intent);
}
bool same_common_evidence(
    const strategy_sim::CommonPluginRouteEvidenceV1& a,
    const strategy_sim::CommonPluginRouteEvidenceV1& b) noexcept {
  const auto& x=a.decision;
  const auto& y=b.decision;
  return a.common_plugin_fingerprint==b.common_plugin_fingerprint &&
      x.path==y.path && x.device==y.device && x.inode==y.inode &&
      x.record_index==y.record_index && x.frame_crc==y.frame_crc &&
      x.reference_cut.path==y.reference_cut.path &&
      x.reference_cut.device==y.reference_cut.device &&
      x.reference_cut.inode==y.reference_cut.inode &&
      x.reference_cut.byte_length==y.reference_cut.byte_length &&
      x.reference_cut.prefix_crc==y.reference_cut.prefix_crc &&
      x.reference_cut.publication_sequence==y.reference_cut.publication_sequence &&
      same_intent(x.intent,y.intent);
}
bool reference_matches(
    const market_reference::MarketReferenceCutV1& reference,
    const strategy_sim::DurableCandidateReceiptV1& candidate,
    const contracts::ExecutionIntentV1& intent) noexcept {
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
template<class F>
struct ScopeExit {
  F action;
  ~ScopeExit() { action(); }
};
std::optional<trading_sim::Grc2FrameV1> read_grc2_frame(
    const std::filesystem::path& path,std::uint64_t sequence) {
  trading_sim::Grc2FrameV1 frame{};
  if (!sequence || sequence>
          std::numeric_limits<std::uint64_t>::max()/frame.size())
    return std::nullopt;
  const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
  if (fd<0) return std::nullopt;
  const auto offset=(sequence-1)*frame.size();
  bool okay=true;
  for (std::size_t at=0;at<frame.size();) {
    const auto count=::pread(fd,frame.data()+at,frame.size()-at,
                             static_cast<off_t>(offset+at));
    if (count<0 && errno==EINTR) continue;
    if (count<=0) { okay=false; break; }
    at+=static_cast<std::size_t>(count);
  }
  ::close(fd);
  return okay ? std::optional(frame) : std::nullopt;
}
} // namespace

Grc2RouteOutboxV1::Grc2RouteOutboxV1(
    std::filesystem::path gro2_path,std::filesystem::path grc2_path,
    execution::ExecutionIngressJournal& ingress,
    trading_sim::Grc2TransitionAnchorV1& anchor,
    const market_reference::TrustedMarketReferenceCutV1& reference,
    const strategy_sim::DurableQuoteDecisionV1& decisions,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    ems::Gro2WalOpenModeV1 mode,std::function<int(int)> sync,
    std::atomic<bool>* pause_before_gateway_publish,
    std::atomic<bool>* entered_before_gateway_publish,
    std::function<ssize_t(int,const void*,std::size_t)> write)
    :grc2_path_(std::move(grc2_path)),ingress_(ingress),anchor_(anchor),
     reference_(reference),decisions_(&decisions),manifest_(manifest),
     registry_(registry),wal_(std::in_place,std::move(gro2_path),mode,
                             std::move(sync),std::move(write)),
     pause_before_gateway_publish_(pause_before_gateway_publish),
     entered_before_gateway_publish_(entered_before_gateway_publish) {}

Grc2RouteOutboxV1::Grc2RouteOutboxV1(
    ems::Gro2ContinuationWriterV1 continuation,std::filesystem::path grc2_path,
    execution::ExecutionIngressJournal& ingress,
    trading_sim::Grc2TransitionAnchorV1& anchor,
    const market_reference::TrustedMarketReferenceCutV1& reference,
    const strategy_sim::DurableQuoteDecisionV1& decisions,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    std::function<int(int)> sync)
    :grc2_path_(std::move(grc2_path)),ingress_(ingress),anchor_(anchor),
     reference_(reference),decisions_(&decisions),manifest_(manifest),
     registry_(registry),wal_(std::in_place,std::move(continuation),std::move(sync)) {}

Grc2RouteOutboxV1::Grc2RouteOutboxV1(
    std::filesystem::path gro2_path,std::filesystem::path grc2_path,
    execution::ExecutionIngressJournal& ingress,
    trading_sim::Grc2TransitionAnchorV1& anchor,
    const market_reference::TrustedMarketReferenceCutV1& reference,
    Grc2LiveCandidateSourceV1 live_candidates,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry,
    ems::Gro2WalOpenModeV1 mode)
    :grc2_path_(std::move(grc2_path)),ingress_(ingress),anchor_(anchor),
     reference_(reference),live_candidates_(std::move(live_candidates)),
     manifest_(manifest),registry_(registry),
     wal_(std::in_place,std::move(gro2_path),mode),
     recovery_source_sequence_(ingress.last_classified_sequence()) {}

Grc2RouteOutboxV1::Grc2RouteOutboxV1(
    ems::Gro2ContinuationWriterV1 continuation,std::filesystem::path grc2_path,
    execution::ExecutionIngressJournal& ingress,
    trading_sim::Grc2TransitionAnchorV1& anchor,
    const market_reference::TrustedMarketReferenceCutV1& reference,
    Grc2LiveCandidateSourceV1 live_candidates,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry)
    :grc2_path_(std::move(grc2_path)),ingress_(ingress),anchor_(anchor),
     reference_(reference),live_candidates_(std::move(live_candidates)),
     manifest_(manifest),registry_(registry),wal_(std::in_place,std::move(continuation)),
     recovery_source_sequence_(ingress.last_classified_sequence()) {}

Grc2RouteOutboxV1::Grc2RouteOutboxV1(
    std::unique_ptr<ems::Gro2ProcessStoreV1> process_store,std::filesystem::path grc2_path,
    execution::ExecutionIngressJournal& ingress,
    trading_sim::Grc2TransitionAnchorV1& anchor,
    const market_reference::TrustedMarketReferenceCutV1& reference,
    const strategy_sim::DurableQuoteDecisionV1& decisions,
    const execution_flow::DurableSourceManifestV1& manifest,
    const execution_flow::DurableIngressSourceRegistry& registry)
    :grc2_path_(std::move(grc2_path)),ingress_(ingress),anchor_(anchor),
     reference_(reference),decisions_(&decisions),manifest_(manifest),
     registry_(registry),process_store_(std::move(process_store)),
     recovery_source_sequence_(ingress.last_classified_sequence()) {}

ems::Gro2PlanStatusV1 Grc2RouteOutboxV1::read_plan(
    std::uint64_t plan_id,ems::Gro2RecordV1& record) const {
  if (process_store_) return process_store_->read_plan(plan_id,record);
  return wal_ ? wal_->read_plan(plan_id,record) : ems::Gro2PlanStatusV1::Unavailable;
}

ems::Gro2ReadyStatusV1 Grc2RouteOutboxV1::append_ready(const ems::Gro2RecordV1& record) {
  if (process_store_) return process_store_->append_ready(record);
  return wal_ ? wal_->append_ready(record) : ems::Gro2ReadyStatusV1::Unavailable;
}

ems::Gro2UnknownStatusV1 Grc2RouteOutboxV1::append_unknown_if_ready(
    const ems::Gro2RecordV1& record) {
  if (process_store_) return process_store_->append_unknown_if_ready(record);
  return wal_ ? wal_->append_unknown_if_ready(record) : ems::Gro2UnknownStatusV1::Unavailable;
}

std::optional<ems::Gro2UnknownEvidenceV1> Grc2RouteOutboxV1::capture_unknown(
    std::uint64_t plan_id) const {
  if (process_store_) return process_store_->capture_unknown(plan_id);
  return wal_ ? wal_->capture_unknown(plan_id) : std::nullopt;
}

std::optional<bool> Grc2RouteOutboxV1::has_ready_version(std::uint16_t version) const {
  if (process_store_) return process_store_->has_ready_version(version);
  return wal_ ? wal_->has_ready_version(version) : std::nullopt;
}

bool Grc2RouteOutboxV1::read_recovery_history() {
  if (!wal_ && !process_store_) return false;
  if (!live_candidates_ || !live_candidates_->recovered_history) return true;
  const auto& source=*live_candidates_;
  const auto& proof=*source.recovered_history;
  const auto* approved=source.approved_rollout ? &*source.approved_rollout : nullptr;
  if (!proof.matches_active_rollout(approved)) return false;
  recovery_history_=strategy_sim::DurableQuoteDecisionV1::read_recovered_history_prefix(
      source.decision_path,source.config,reference_.evidence(),proof);
  if (!recovery_history_ || !proof.writer_active() ||
      (approved && !strategy_sim::DurableRolloutPolicyV1::verifies_cut(*approved)))
    return false;
  const bool promotion_configured=!source.promotion_path.empty() ||
      source.promotion_binding || source.promotion_recovered_history;
  const auto promoted_ready=has_ready_version(
      ems::kGro2PromotedProofVersion);
  const auto common_ready=has_ready_version(
      ems::kGro2CommonPluginProofVersion);
  if (!promoted_ready || (*promoted_ready && !promotion_configured))
    return false;
  if (!common_ready || (*common_ready &&
      (source.common_path.empty() || source.common_approval_paths.empty() ||
       source.common_module_path.empty() || source.common_helper_path.empty())))
    return false;
  if (source.common_recovered_history) {
    if (!source.common_binding ||
        source.common_binding->qd_path!=source.decision_path) return false;
    common_recovery_history_=
        strategy_sim::DurableCommonPluginDecisionV1::
            read_recovered_history_prefix(source.common_path,
                *source.common_binding,source.config,
                source.common_approval_paths,*source.common_recovered_history);
    if (!common_recovery_history_ ||
        !source.common_recovered_history->writer_active()) return false;
  } else if (*common_ready && source.common_fence_path.empty()) {
    return false;
  }
  if (!promotion_configured) return true;
  if (!*promoted_ready && !source.promotion_recovered_history)
    return true;
  const bool historical_promotion=approved && source.promotion_binding &&
      source.promotion_binding->approval!=*approved &&
      strategy_sim::DurableRolloutPolicyV1::verifies_historical_cut(
          source.promotion_binding->scope,
          source.promotion_binding->approval,*approved);
  if (source.promotion_path.empty() || !source.promotion_binding ||
      !source.promotion_recovered_history ||
      source.promotion_binding->qd_path!=source.decision_path ||
      !approved || (source.promotion_binding->approval!=*approved &&
                     !historical_promotion))
    return false;
  promotion_recovery_history_=
      strategy_sim::DurablePluginDecisionV1::read_recovered_history_prefix(
          source.promotion_path,*source.promotion_binding,
          *source.promotion_recovered_history);
  return promotion_recovery_history_.has_value() &&
      source.promotion_recovered_history->writer_active();
}

std::optional<strategy_sim::CommonPluginRouteEvidenceV1>
Grc2RouteOutboxV1::common_evidence(
    std::uint64_t plan_id,std::uint64_t qd_index) const {
  if (!live_candidates_ || !qd_index) return std::nullopt;
  const auto& source=*live_candidates_;
  const auto retained=common_proofs_.find(plan_id);
  if (retained!=common_proofs_.end() && source.common_binding) {
    const auto current=strategy_sim::read_common_plugin_route_evidence_v1(
        source.common_path,*source.common_binding,source.config,
        source.reference_path,source.common_approval_paths,
        source.common_module_path,source.common_helper_path,
        retained->second.common,retained->second.raw);
    if (current && current->decision.record_index==qd_index)
      return current;
  }
  if (!source.recovered_history) return std::nullopt;
  const auto raw=strategy_sim::DurableQuoteDecisionV1::
      read_recovered_history_prefix(source.decision_path,source.config,
          reference_.evidence(),*source.recovered_history);
  if (!raw || !source.recovered_history->writer_active())
    return std::nullopt;
  if (common_recovery_history_ && source.common_recovered_history &&
      source.common_binding) {
    const auto history=strategy_sim::DurableCommonPluginDecisionV1::
        read_recovered_history_prefix(source.common_path,
            *source.common_binding,source.config,
            source.common_approval_paths,*source.common_recovered_history);
    if (history && source.common_recovered_history->writer_active()) {
      const auto current=strategy_sim::
          read_recovered_common_plugin_route_evidence_v1(
              *raw,*history,source.config,source.common_approval_paths,
              source.common_module_path,source.common_helper_path,qd_index);
      if (current) return current;
    }
  }
  if (source.common_fence_path.empty()) return std::nullopt;
  return strategy_sim::read_fenced_common_plugin_route_evidence_v1(
      *raw,source.common_path,source.common_fence_path,source.config,
      source.common_approval_paths,source.common_module_path,
      source.common_helper_path,qd_index);
}

std::optional<strategy_sim::DurableCandidateReceiptV1>
Grc2RouteOutboxV1::candidate_receipt(
    std::uint64_t plan_id,std::size_t candidate_index,
    const strategy_sim::TrustedDurableCandidateReceiptV1* proof) const {
  // A fresh owner receipt already checks the full decision file and
  // historical reference. Keep independent checks across evidence reads,
  // queue reservation and publication, and for any caller-supplied proof.
  if (decisions_) return decisions_->candidate_receipt(candidate_index);
  if (!proof) {
    const auto found=live_proofs_.find(plan_id);
    if (found==live_proofs_.end()) return std::nullopt;
    proof=&found->second;
  }
  const auto& approved=live_candidates_->approved_rollout;
  if (!proof->matches_rollout(approved ? &*approved : nullptr) ||
      (approved && !strategy_sim::DurableRolloutPolicyV1::verifies_cut(*approved)))
    return std::nullopt;
  if (approved) {
    const auto& config=live_candidates_->config;
    const auto& quote=config.source;
    const strategy_sim::RolloutScopeV1 scope{
        quote.tenant,quote.feed,quote.partition,quote.epoch,
        config.venue,config.instrument};
    const auto policy=strategy_sim::DurableRolloutPolicyV1::approved_policy_for(
        scope,*approved,candidate_index+1);
    if (!policy || (policy->stage==strategy_sim::RolloutStageV1::OfflinePromoted &&
                    strategy_sim::cohort_selects(*policy,candidate_index+1)))
      return std::nullopt;
  }
  if (live_candidates_->recovered_history &&
      !proof->matches_recovered_writer(*live_candidates_->recovered_history))
    return std::nullopt;
  auto receipt=strategy_sim::DurableQuoteDecisionV1::read_candidate_prefix(
      live_candidates_->decision_path,live_candidates_->config,
      live_candidates_->reference_path,*proof);
  if (receipt && receipt->record_index && receipt->record_index-1==candidate_index)
    return receipt;
  return std::nullopt;
}

std::optional<ems::Gro2RecordV1> Grc2RouteOutboxV1::validated_record(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
    std::size_t candidate_index,std::uint64_t expected_session,
    const strategy_sim::TrustedDurableCandidateReceiptV1* proof,
    const strategy_sim::PromotedRouteEvidenceV1* promoted,
    const strategy_sim::CommonPluginRouteEvidenceV1* common) const {
  // A live copy from the previous writer also expires at restart. An exact
  // Unknown retry checks persisted identity without deriving a fresh Ready.
  if (permit.recovered() || permit.ack().record.sequence<=anchor_.recovery_sequence())
    return std::nullopt;
  if (promoted && common) return std::nullopt;
  if (decisions_ && decisions_->requires_rollout()) return std::nullopt;
  const auto& ack=permit.ack();
  const auto& record=ack.record;
  const auto& command=record.command;
  const auto& intent=command.intent;
  const auto& admission=permit.admission();
  const auto& hold=permit.hold();
  const auto& source=record.ingress;
  const auto& authority=record.source_authority;
  const auto candidate=common ? std::optional(common->decision) :
      promoted ? std::optional(promoted->decision) :
      candidate_receipt(plan_id,candidate_index,proof);
  const auto current=ingress_.validated_complete_prefix_cut();
  const auto file=ingress_.file_identity();
  const auto registry_cut=registry_.capture_cut();
  const auto manifest_file=manifest_.file_identity();
  if (!plan_id || !expected_session || grc2_path_!=anchor_.journal_path() ||
      record.prepared_status!=trading_sim::RiskOmsStatusV1::Ready ||
      !record.sequence || !record.prospective_token ||
      !source.sequence || !source.byte_size || !candidate ||
      (promoted && (!live_candidates_ || !promoted->promotion_fingerprint ||
                    candidate->record_index!=candidate_index+1)) ||
      (common && (!live_candidates_ || !common->common_plugin_fingerprint ||
                  candidate->record_index!=candidate_index+1)) ||
      !same_intent(candidate->intent,intent) ||
      !reference_matches(reference_.evidence(),*candidate,intent) ||
      !market_reference::DurableMarketReferenceV1::verify_current(reference_) ||
      !anchor_.verifies_witnessed_ack(ack) ||
      !ingress_.healthy() || !ingress_.path_identity_matches() ||
      !file || !current || !same_stream(ingress_.stream(),source.stream) ||
      file->device!=source.file.device || file->inode!=source.file.inode ||
      current->sequence!=source.sequence ||
      current->byte_size!=source.byte_size ||
      current->crc32!=source.prefix_crc32 ||
      admission.token!=record.prospective_token ||
      admission.command_id!=command.risk_command_id ||
      !same_intent(admission.intent,intent) ||
      hold.route!=oms::Route::External ||
      hold.order!=command.order_id ||
      hold.revision!=command.order_revision ||
      hold.lots!=intent.open_quantity_lots ||
      hold.cancel_pending || hold.cancel_confirmed ||
      intent.risk_admission_token!=0 ||
      !manifest_.healthy() || !registry_.healthy() ||
      !registry_.path_identity_matches() ||
      manifest_.required().size()!=1 || registry_.sources().size()!=1 ||
      !manifest_.matches(registry_) || !registry_cut ||
      registry_cut->version!=1 ||
      !registry_.verify_cut(*registry_cut,
          execution_flow::SourceCutMatchMode::Exact) ||
      authority.manifest_generation!=manifest_.generation() ||
      authority.manifest_device!=manifest_file.first ||
      authority.manifest_inode!=manifest_file.second ||
      authority.manifest_checksum!=manifest_.checksum() ||
      authority.manifest_path_hash!=
          trading_sim::grc2_path_hash_v1(manifest_.path()) ||
      authority.registry_device!=registry_cut->device ||
      authority.registry_inode!=registry_cut->inode ||
      authority.registry_byte_size!=registry_cut->byte_size ||
      authority.registry_prefix_crc32!=registry_cut->prefix_crc32 ||
      authority.registry_path_hash!=
          trading_sim::grc2_path_hash_v1(registry_.path()) ||
      !same_stream(manifest_.required().front(),source.stream) ||
      !same_stream(registry_.sources().front().stream,source.stream) ||
      registry_.sources().front().path!=ingress_.path() ||
      registry_.sources().front().device!=source.file.device ||
      registry_.sources().front().inode!=source.file.inode)
    return std::nullopt;

  const auto& ref=reference_.evidence();
  ems::Gro2RecordV1 ready{};
  ready.version=common ? ems::kGro2CommonPluginProofVersion :
      promoted ? ems::kGro2PromotedProofVersion :
      live_candidates_ ? ems::kGro2LiveProofVersion : 3;
  auto& f=ready.fields;
  const auto command_fields=grc2_route_command_fields(plan_id,permit);
  std::copy(command_fields.begin(),command_fields.end(),f.begin());
  f[24]=candidate->device; f[25]=candidate->inode;
  f[26]=candidate->record_index; f[27]=candidate->frame_crc;
  f[28]=strategy_sim::candidate_receipt_fingerprint(*candidate);
  f[29]=ref.publication_sequence; f[30]=ref.device;
  f[31]=ref.inode; f[32]=ref.byte_length; f[33]=ref.prefix_crc;
  f[34]=manifest_.generation(); f[35]=manifest_file.first;
  f[36]=manifest_file.second; f[37]=registry_cut->device;
  f[38]=registry_cut->inode; f[39]=registry_cut->byte_size;
  f[40]=registry_cut->prefix_crc32;
  f[41]=trading_sim::grc2_path_hash_v1(grc2_path_);
  f[42]=trading_sim::grc2_path_hash_v1(candidate->path);
  f[43]=trading_sim::grc2_path_hash_v1(ref.path);
  f[44]=authority.manifest_path_hash;
  f[45]=authority.registry_path_hash;
  f[46]=expected_session;
  if (promoted) f[47]=promoted->promotion_fingerprint;
  if (common) f[47]=common->common_plugin_fingerprint;
  // Both versions retain the fixed 404-byte layout.
  const auto after=ingress_.validated_complete_prefix_cut();
  if (!ems::valid_gro2_record_v1(ready) ||
      !anchor_.verifies_witnessed_ack(ack) ||
      (!promoted && !common &&
       (decisions_ ? !decisions_->verifies_candidate(*candidate) :
                    !candidate_receipt(plan_id,candidate_index,proof))) ||
      !market_reference::DurableMarketReferenceV1::verify_current(reference_) ||
      !registry_.verify_cut(*registry_cut,
          execution_flow::SourceCutMatchMode::Exact) ||
      !after || after->sequence!=current->sequence ||
      after->byte_size!=current->byte_size ||
      after->crc32!=current->crc32)
    return std::nullopt;
  return ready;
}

ems::Gro2ReadyStatusV1 Grc2RouteOutboxV1::enqueue_promoted_ready(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
    std::size_t candidate_index,std::uint64_t expected_session,
    const strategy_sim::TrustedPromotedDecisionReceiptV1& promotion,
    const strategy_sim::TrustedDurableQuoteRecordReceiptV1& raw) {
  using Status=ems::Gro2ReadyStatusV1;
  if (!healthy() || !live_candidates_ ||
      live_candidates_->promotion_path.empty() ||
      !live_candidates_->promotion_binding ||
      live_candidates_->promotion_binding->qd_path!=
          live_candidates_->decision_path ||
      live_candidates_->promotion_binding->approval!=
          live_candidates_->approved_rollout ||
      !promotion.prefix_size() || !raw.prefix_size() ||
      promotion.prefix_size()>live_candidates_->max_retained_bytes ||
      raw.prefix_size()>
          live_candidates_->max_retained_bytes-promotion.prefix_size())
    return Status::Unavailable;
  const auto read=[&] {
    return strategy_sim::read_promoted_route_evidence_v1(
        live_candidates_->promotion_path,
        *live_candidates_->promotion_binding,live_candidates_->config,
        live_candidates_->reference_path,promotion,raw);
  };
  const auto evidence=read();
  if (!evidence || evidence->decision.record_index!=candidate_index+1)
    return Status::Unavailable;
  const auto record=validated_record(plan_id,permit,candidate_index,
      expected_session,nullptr,&*evidence);
  const auto after=read();
  if (!record || !after || !same_promoted_evidence(*after,*evidence))
    return Status::Unavailable;
  const auto bytes=promotion.prefix_size()+raw.prefix_size();
  if (!promoted_proofs_.contains(plan_id) &&
      bytes>live_candidates_->max_retained_bytes-live_proof_bytes_)
    return Status::Unavailable;
  const auto [entry,inserted]=promoted_proofs_.try_emplace(
      plan_id,PromotedProofPair{promotion,raw});
  const auto status=append_ready(*record);
  if (inserted && (status==Status::Appended || status==Status::Replay))
    live_proof_bytes_+=bytes;
  else if (inserted)
    promoted_proofs_.erase(entry);
  return status;
}

ems::Gro2ReadyStatusV1 Grc2RouteOutboxV1::enqueue_ready(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
    std::size_t candidate_index,std::uint64_t expected_session,
    const strategy_sim::TrustedDurableCandidateReceiptV1* proof) {
  using Status=ems::Gro2ReadyStatusV1;
  if (!healthy() || live_candidates_.has_value()!=(proof!=nullptr))
    return Status::Unavailable;
  const auto record=validated_record(
      plan_id,permit,candidate_index,expected_session,proof);
  if (!record) return Status::Unavailable;
  if (!proof || live_proofs_.contains(plan_id)) return append_ready(*record);
  const auto bytes=proof->prefix_size();
  if (!bytes || bytes>live_candidates_->max_retained_bytes-live_proof_bytes_)
    return Status::Unavailable;
  const auto entry=live_proofs_.emplace(plan_id,*proof).first;
  const auto status=append_ready(*record);
  if (status==Status::Appended || status==Status::Replay)
    live_proof_bytes_+=bytes;
  else
    live_proofs_.erase(entry);
  return status;
}

ems::Gro2ReadyStatusV1 Grc2RouteOutboxV1::enqueue_common_plugin_ready(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
    std::size_t candidate_index,std::uint64_t expected_session,
    const strategy_sim::TrustedCommonPluginDecisionReceiptV1& common,
    const strategy_sim::TrustedDurableQuoteRecordReceiptV1& raw) {
  using Status=ems::Gro2ReadyStatusV1;
  if (!healthy() || !live_candidates_ ||
      live_candidates_->common_path.empty() ||
      !live_candidates_->common_binding ||
      live_candidates_->common_binding->qd_path!=
          live_candidates_->decision_path ||
      !common.prefix_size() || !raw.prefix_size() ||
      common.prefix_size()>live_candidates_->max_retained_bytes ||
      raw.prefix_size()>
          live_candidates_->max_retained_bytes-common.prefix_size())
    return Status::Unavailable;
  const auto read=[&] {
    const auto& source=*live_candidates_;
    return strategy_sim::read_common_plugin_route_evidence_v1(
        source.common_path,*source.common_binding,source.config,
        source.reference_path,source.common_approval_paths,
        source.common_module_path,source.common_helper_path,common,raw);
  };
  const auto evidence=read();
  if (!evidence || evidence->decision.record_index!=candidate_index+1)
    return Status::Unavailable;
  const auto record=validated_record(plan_id,permit,candidate_index,
      expected_session,nullptr,nullptr,&*evidence);
  const auto after=read();
  if (!record || !after || !same_common_evidence(*after,*evidence))
    return Status::Unavailable;
  const auto bytes=common.prefix_size()+raw.prefix_size();
  if (!common_proofs_.contains(plan_id) &&
      bytes>live_candidates_->max_retained_bytes-live_proof_bytes_)
    return Status::Unavailable;
  const auto [entry,inserted]=common_proofs_.try_emplace(
      plan_id,CommonProofPair{common,raw});
  const auto status=append_ready(*record);
  if (inserted && (status==Status::Appended || status==Status::Replay))
    live_proof_bytes_+=bytes;
  else if (inserted)
    common_proofs_.erase(entry);
  return status;
}

ems::Gro2ReadyStatusV1 Grc2RouteOutboxV1::enqueue_fenced_common_plugin_ready(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
    std::size_t candidate_index,std::uint64_t expected_session) {
  using Status=ems::Gro2ReadyStatusV1;
  if (!healthy() || !live_candidates_ ||
      candidate_index==std::numeric_limits<std::size_t>::max() ||
      !live_candidates_->recovered_history ||
      live_candidates_->common_fence_path.empty())
    return Status::Unavailable;
  const auto read=[&] {
    const auto& source=*live_candidates_;
    const auto raw=strategy_sim::DurableQuoteDecisionV1::
        read_recovered_history_prefix(source.decision_path,source.config,
            reference_.evidence(),*source.recovered_history);
    if (!raw || !source.recovered_history->writer_active())
      return std::optional<strategy_sim::CommonPluginRouteEvidenceV1>{};
    return strategy_sim::read_fenced_common_plugin_route_evidence_v1(
        *raw,source.common_path,source.common_fence_path,source.config,
        source.common_approval_paths,source.common_module_path,
        source.common_helper_path,candidate_index+1);
  };
  const auto evidence=read();
  if (!evidence || evidence->decision.record_index!=candidate_index+1)
    return Status::Unavailable;
  const auto record=validated_record(plan_id,permit,candidate_index,
      expected_session,nullptr,nullptr,&*evidence);
  const auto after=read();
  if (!record || !after || !same_common_evidence(*after,*evidence))
    return Status::Unavailable;
  return append_ready(*record);
}

ems::Gro2ClaimStatusV1 Grc2RouteOutboxV1::claim_fresh(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
    std::size_t candidate_index,std::uint64_t expected_session,
    ems::GatewayClaimQueueV1& gateway_queue,
    const std::function<bool()>& verify_publication_authority) {
  return claim_fresh_impl(plan_id,permit,candidate_index,expected_session,
                          gateway_queue,verify_publication_authority,false);
}

ems::Gro2ClaimStatusV1 Grc2RouteOutboxV1::claim_fresh_impl(
    std::uint64_t plan_id,const Grc2RoutePermitV1& permit,
    std::size_t candidate_index,std::uint64_t expected_session,
    ems::GatewayClaimQueueV1& gateway_queue,
    const std::function<bool()>& verify_publication_authority,bool local_owner_guard,
    RouteStorageFaultV1* signal) {
  using PlanStatus=ems::Gro2PlanStatusV1;
  ems::Gro2RecordV1 first_ready;
  const auto state=read_plan(plan_id,first_ready);
  if (state==PlanStatus::Unavailable) return ems::Gro2ClaimStatusV1::IoError;
  if (!candidate_source_active()) return ems::Gro2ClaimStatusV1::Unavailable;
  if (state==PlanStatus::Missing) return ems::Gro2ClaimStatusV1::Missing;
  if (state==PlanStatus::Unknown) {
    const auto& fields=first_ready.fields;
    const auto command_fields=grc2_route_command_fields(plan_id,permit);
    if (first_ready.version<3 || !fields[26] || fields[26]-1!=candidate_index ||
        !expected_session || fields[46]!=expected_session ||
        grc2_path_!=anchor_.journal_path() ||
        fields[41]!=trading_sim::grc2_path_hash_v1(grc2_path_) ||
        !std::equal(command_fields.begin(),command_fields.end(),fields.begin()) ||
        !anchor_.verifies_witnessed_ack(permit.ack()))
      return ems::Gro2ClaimStatusV1::Unavailable;
    ems::Gro2RecordV1 current;
    if (read_plan(plan_id,current)!=PlanStatus::Unknown ||
        current.version!=first_ready.version || current.fields!=fields)
      return ems::Gro2ClaimStatusV1::Unavailable;
    return ems::Gro2ClaimStatusV1::AlreadyUnknown;
  }
  const auto evidence_matches=[&](const ems::Gro2RecordV1& persisted) {
    if (persisted.version==ems::kGro2LiveProofVersion && !live_proofs_.contains(plan_id))
      return false;
    std::optional<ems::Gro2RecordV1> expected;
    if (persisted.version==ems::kGro2CommonPluginProofVersion) {
      const auto evidence=common_evidence(plan_id,candidate_index+1);
      if (!evidence || evidence->decision.record_index!=candidate_index+1)
        return false;
      expected=validated_record(plan_id,permit,candidate_index,
          expected_session,nullptr,nullptr,&*evidence);
      const auto after=common_evidence(plan_id,candidate_index+1);
      if (!after || !same_common_evidence(*after,*evidence)) return false;
    } else if (persisted.version==ems::kGro2PromotedProofVersion) {
      const auto retained=promoted_proofs_.find(plan_id);
      if (retained==promoted_proofs_.end() || !live_candidates_ ||
          !live_candidates_->promotion_binding) return false;
      const auto& pair=retained->second;
      const auto read=[&] {
        return strategy_sim::read_promoted_route_evidence_v1(
            live_candidates_->promotion_path,
            *live_candidates_->promotion_binding,live_candidates_->config,
            live_candidates_->reference_path,pair.promotion,pair.raw);
      };
      const auto evidence=read();
      if (!evidence || evidence->decision.record_index!=candidate_index+1)
        return false;
      expected=validated_record(plan_id,permit,candidate_index,
          expected_session,nullptr,&*evidence);
      const auto after=read();
      if (!after || !same_promoted_evidence(*after,*evidence)) return false;
    } else {
      expected=validated_record(plan_id,permit,candidate_index,
          expected_session);
    }
    return expected && expected->version==persisted.version &&
           expected->fields==persisted.fields;
  };
  const auto matches_ready=[&](const ems::Gro2RecordV1& persisted,PlanStatus expected_state,
                               bool* active=nullptr) {
    if (!evidence_matches(persisted)) return false;
    ems::Gro2RecordV1 current;
    const auto observed=active && process_store_ ?
        process_store_->read_plan_with_location(plan_id,current,*active) : read_plan(plan_id,current);
    return observed==expected_state && current.version==persisted.version &&
           current.fields==persisted.fields;
  };
  const auto recheck_ready=[&](PlanStatus expected_state) {
    ems::Gro2RecordV1 current;
    return read_plan(plan_id,current)==expected_state &&
           matches_ready(current,expected_state);
  };
  bool active_ready{};
  if (!matches_ready(first_ready,PlanStatus::Ready,&active_ready))
    return ems::Gro2ClaimStatusV1::Unavailable;
  if (!gateway_queue.active_session_matches(expected_session))
    return ems::Gro2ClaimStatusV1::Unavailable;
  const auto& command=permit.ack().record.command;
  const auto& intent=command.intent;
  const ems::RoutePlanV1 plan{
      plan_id,intent.intent_id,intent.tenant_id,intent.account_id,
      command.order_id,command.order_revision,command.reservation_id,
      intent.venue_id,intent.instrument_id,intent.open_quantity_lots,
      permit.admission().token,intent.side,intent.limit_price_ticks,
      expected_session};
  const auto reserved=gateway_queue.try_reserve(plan);
  if (reserved==ems::GatewayReserveStatusV1::Backpressure)
    return ems::Gro2ClaimStatusV1::Backpressure;
  if (reserved!=ems::GatewayReserveStatusV1::Reserved)
    return ems::Gro2ClaimStatusV1::Unavailable;
  ScopeExit cancel{[&] { gateway_queue.cancel_reserved(); }};
  // A successful local reservation copies a value into a hidden queue slot.
  // It invokes no callback, performs no I/O and publishes nothing. For a
  // fresh active V3 plan the preceding closing read also opens the next
  // evidence check. Compare-and-append still rereads the full Ready and
  // checks the current authority before any write.
  const bool adjacent=active_ready && first_ready.version==3 && decisions_ &&
      !live_candidates_ && !recovery_history_ && !permit.recovered() &&
      permit.ack().record.sequence>anchor_.recovery_sequence();
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  using Pause=detail::Grc2PlanPauseV1;
  if (adjacent && detail::grc2_plan_pause.load(std::memory_order_acquire)==Pause::Reservation) {
    detail::grc2_plan_pause.store(Pause::Entered,std::memory_order_release);
    while (detail::grc2_plan_pause.load(std::memory_order_acquire)==Pause::Entered)
      std::this_thread::yield();
  }
#endif
  const auto commit_unknown=[&](bool share) {
    ems::Gro2RecordV1 current;
    if (share) {
      if (process_store_->completion_link_current() && evidence_matches(first_ready))
        return append_unknown_if_ready(first_ready);
      // A rejected cross-check must not mask simultaneous WAL damage.
      (void)read_plan(plan_id,current);
      return ems::Gro2UnknownStatusV1::Unavailable;
    }
    if (read_plan(plan_id,current)!=PlanStatus::Ready ||
        current.version!=first_ready.version || current.fields!=first_ready.fields ||
        !evidence_matches(current)) return ems::Gro2UnknownStatusV1::Unavailable;
    return append_unknown_if_ready(current);
  };
  auto written=commit_unknown(adjacent);
  const bool close_under_fence=adjacent && local_owner_guard && verify_publication_authority &&
      written==ems::Gro2UnknownStatusV1::Appended &&
      !pause_before_gateway_publish_ && !entered_before_gateway_publish_;
  if (written==ems::Gro2UnknownStatusV1::SegmentFull && rotate_for_claim_) {
    if (!rotate_for_claim_()) return ems::Gro2ClaimStatusV1::IoError;
    if (!gateway_queue.active_session_matches(expected_session))
      return ems::Gro2ClaimStatusV1::Unavailable;
    written=commit_unknown(false); // Rotation changes the selected segment.
  }
  if (written!=ems::Gro2UnknownStatusV1::Appended)
    return written==ems::Gro2UnknownStatusV1::IoError ?
        ems::Gro2ClaimStatusV1::IoError :
        ems::Gro2ClaimStatusV1::Unavailable;
  const auto matches_active_unknown=[&] {
    bool active{};
    ems::Gro2RecordV1 current;
    return process_store_->read_plan(plan_id,current,active)==PlanStatus::Unknown && active &&
           current.kind==first_ready.kind && current.version==first_ready.version &&
           current.fields==first_ready.fields;
  };
  // The verified append opens the first external evidence check. For an
  // uninterrupted, local-only guard, defer its closing read until after
  // acquiring the fence. No pre-lock Plan can authorize publication.
  if (close_under_fence) {
    if (!evidence_matches(first_ready)) {
      (void)matches_active_unknown(); // Do not mask simultaneous WAL damage.
      return ems::Gro2ClaimStatusV1::Unavailable;
    }
  } else if (!matches_ready(first_ready,PlanStatus::Unknown))
    return ems::Gro2ClaimStatusV1::Unavailable;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  // The test thread already holds the real publication fence.
  if (detail::grc2_plan_pause.load(std::memory_order_acquire)==Pause::BeforeFence)
    detail::grc2_plan_pause.store(Pause::Entered,std::memory_order_release);
#endif
  if (entered_before_gateway_publish_)
    entered_before_gateway_publish_->store(true,std::memory_order_release);
  while (pause_before_gateway_publish_ &&
         pause_before_gateway_publish_->load(std::memory_order_acquire))
    std::this_thread::yield();
  // Hold the publication fence through both independent authority checks
  // and the queue handoff. Resolve corrections before the final route read.
  std::optional<runtime::RetirementPublicationFenceV1> publication;
  if (verify_publication_authority) {
    {
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
      ClaimFenceMeasurement measurement;
#endif
      publication.emplace(::getpid());
    }
    if (!verify_publication_authority())
      return ems::Gro2ClaimStatusV1::Unavailable;
  }
  if (close_under_fence) {
    // This independent read also opens the in-fence evidence check.
    if (!matches_active_unknown()) return ems::Gro2ClaimStatusV1::Unavailable;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
    if (detail::grc2_plan_pause.load(std::memory_order_acquire)==Pause::Publication) {
      detail::grc2_plan_pause.store(Pause::Entered,std::memory_order_release);
      while (detail::grc2_plan_pause.load(std::memory_order_acquire)==Pause::Entered)
        std::this_thread::yield();
    }
#endif
    const bool verified=evidence_matches(first_ready);
    if (!matches_active_unknown() || !verified) return ems::Gro2ClaimStatusV1::Unavailable;
  } else if (!recheck_ready(PlanStatus::Unknown)) return ems::Gro2ClaimStatusV1::Unavailable;
  if (process_store_ && !process_store_->publication_current()) return ems::Gro2ClaimStatusV1::IoError;
  if (signal && !signal->observe()) return ems::Gro2ClaimStatusV1::IoError;
  // Serialize only the final handoff. No callbacks or file I/O under this lock.
  std::unique_lock<std::mutex> lock;
  if (signal) {
    lock=std::unique_lock(signal->publication_);
    if (signal->failed()) return ems::Gro2ClaimStatusV1::IoError;
  }
  gateway_queue.publish_reserved();
  return ems::Gro2ClaimStatusV1::Claimed;
}

std::optional<ems::RoutePlanV1>
Grc2RouteOutboxV1::session_bound_unknown_plan_for_source(
    std::uint64_t plan_id,
    const execution::AsyncIngressSourceCutV1& source) const {
  if (!source.prefix.sequence) return std::nullopt;
  return session_bound_unknown_plan(plan_id,source,source.prefix.sequence);
}

std::optional<Grc2SettlementRouteEvidenceV1>
Grc2RouteOutboxV1::settlement_evidence_for_source(std::uint64_t plan_id,
    const execution::AsyncIngressSourceCutV1& source,
    std::uint64_t report_sequence) const {
  std::optional<Grc2SettlementRouteEvidenceV1> evidence;
  if (!report_sequence || report_sequence>source.prefix.sequence ||
      !session_bound_unknown_plan(plan_id,source,report_sequence,&evidence))
    return std::nullopt;
  return evidence;
}

std::optional<ems::RoutePlanV1>
Grc2RouteOutboxV1::session_bound_unknown_plan_for_candidate(
    const runtime::EventEnvelopeV1& candidate) const {
  const auto stream=ingress_.stream();
  if (!candidate.valid() || candidate.tenant_id!=stream.tenant_id ||
      candidate.producer_id!=stream.producer_id ||
      candidate.partition_key!=stream.partition_key ||
      candidate.producer_sequence<=ingress_.last_durable_sequence())
    return std::nullopt;
  const auto file=ingress_.file_identity();
  const auto prefix=ingress_.last_durable_sequence() ?
      ingress_.validated_complete_prefix_cut() :
      ingress_.validated_empty_source_cut();
  if (!file || !prefix) return std::nullopt;
  return session_bound_unknown_plan(candidate.correlation_id,
      {stream,*file,*prefix},candidate.producer_sequence);
}

std::optional<ems::RoutePlanV1> Grc2RouteOutboxV1::session_bound_unknown_plan(
    std::uint64_t plan_id,const execution::AsyncIngressSourceCutV1& source,
    std::uint64_t report_sequence,
    std::optional<Grc2SettlementRouteEvidenceV1>* evidence,
    bool witnessed_pending_fill) const {
  if (witnessed_pending_fill &&
      (report_sequence<=source.prefix.sequence ||
       report_sequence-source.prefix.sequence!=1 || !recovery_history_ ||
       source.prefix.sequence!=recovery_source_sequence_))
    return std::nullopt;
  using PlanStatus=ems::Gro2PlanStatusV1;
  ems::Gro2RecordV1 ready;
  bool active_unknown{};
  const auto state=process_store_ ? process_store_->read_plan(plan_id,ready,active_unknown) :
                                   read_plan(plan_id,ready);
  if (state!=PlanStatus::Unknown) return std::nullopt;
  const bool promoted=ready.version==ems::kGro2PromotedProofVersion;
  const bool common=ready.version==ems::kGro2CommonPluginProofVersion;
  if (decisions_ && decisions_->requires_rollout() &&
      ready.version!=ems::kGro2LiveProofVersion)
    return std::nullopt;
  const auto& f=ready.fields;
  if (ready.version==2) {
    if (evidence || live_candidates_) return std::nullopt;
    const auto file=ingress_.file_identity();
    const auto manifest_file=manifest_.file_identity();
    const auto cut=registry_.capture_cut();
    if (!plan_id || f[0]!=plan_id || !f[46] ||
        !ingress_.healthy() || !ingress_.path_identity_matches() ||
        !file || !same_stream(source.stream,ingress_.stream()) ||
        source.file.device!=file->device ||
        source.file.inode!=file->inode ||
        !(source.prefix.sequence ?
          ingress_.validates_complete_prefix_cut(source.prefix) :
          ingress_.validates_source_genesis_cut(source.prefix)) ||
        !manifest_.healthy() || !registry_.healthy() ||
        !registry_.path_identity_matches() ||
        manifest_.required().size()!=1 ||
        registry_.sources().size()!=1 ||
        !manifest_.matches(registry_) || !cut || cut->version!=1 ||
        f[2]!=source.stream.tenant_id ||
        f[34]!=manifest_.generation() ||
        f[35]!=manifest_file.first || f[36]!=manifest_file.second ||
        f[37]!=cut->device || f[38]!=cut->inode ||
        f[39]!=cut->byte_size || f[40]!=cut->prefix_crc32 ||
        f[44]!=trading_sim::grc2_path_hash_v1(manifest_.path()) ||
        f[45]!=trading_sim::grc2_path_hash_v1(registry_.path()) ||
        !same_stream(manifest_.required().front(),source.stream) ||
        !same_stream(registry_.sources().front().stream,source.stream) ||
        registry_.sources().front().path!=ingress_.path() ||
        registry_.sources().front().device!=file->device ||
        registry_.sources().front().inode!=file->inode ||
        !registry_.verify_cut(*cut,
            execution_flow::SourceCutMatchMode::Exact))
      return std::nullopt;
    ems::Gro2RecordV1 current;
    if (read_plan(plan_id,current)!=PlanStatus::Unknown ||
        current.version!=ready.version || current.fields!=ready.fields)
      return std::nullopt;
    return ems::RoutePlanV1{f[0],f[1],f[2],f[3],f[4],f[5],f[6],f[7],f[8],
        f[9],f[10],static_cast<contracts::Side>(f[11]),
        std::bit_cast<std::int64_t>(f[12]),f[46]};
  }
  const bool requires_live=ready.version==ems::kGro2LiveProofVersion ||
      promoted || common;
  if (ready.version!=3 && !requires_live) return std::nullopt;
  // Historical V4 Unknown evidence can validate facts within the durable
  // source prefix. New economic reports require the active proof.
  if (requires_live && !live_candidates_ && !witnessed_pending_fill &&
      report_sequence>source.prefix.sequence)
    return std::nullopt;
  const auto file=ingress_.file_identity();
  const auto cut=registry_.capture_cut();
  const auto manifest_file=manifest_.file_identity();
  if (!plan_id || f[0]!=plan_id || !f[46] ||
      ((promoted || common) ? !f[47] : f[47]) ||
      grc2_path_!=anchor_.journal_path() ||
      f[41]!=trading_sim::grc2_path_hash_v1(grc2_path_) ||
      !ingress_.healthy() || !ingress_.path_identity_matches() ||
      !file || !same_stream(source.stream,ingress_.stream()) ||
      source.file.device!=file->device || source.file.inode!=file->inode ||
      !source.prefix.sequence || !source.prefix.byte_size ||
      !ingress_.validates_complete_prefix_cut(source.prefix) ||
      !manifest_.healthy() || !registry_.healthy() ||
      !registry_.path_identity_matches() ||
      manifest_.required().size()!=1 || registry_.sources().size()!=1 ||
      !manifest_.matches(registry_) || !cut || cut->version!=1 ||
      !registry_.verify_cut(*cut,
          execution_flow::SourceCutMatchMode::Exact) ||
      f[34]!=manifest_.generation() ||
      f[35]!=manifest_file.first || f[36]!=manifest_file.second ||
      f[37]!=cut->device || f[38]!=cut->inode ||
      f[39]!=cut->byte_size || f[40]!=cut->prefix_crc32 ||
      f[44]!=trading_sim::grc2_path_hash_v1(manifest_.path()) ||
      f[45]!=trading_sim::grc2_path_hash_v1(registry_.path()) ||
      !same_stream(manifest_.required().front(),source.stream) ||
      !same_stream(registry_.sources().front().stream,source.stream) ||
      registry_.sources().front().path!=ingress_.path() ||
      registry_.sources().front().device!=file->device ||
      registry_.sources().front().inode!=file->inode ||
      !f[26] || f[26]-1>std::numeric_limits<std::size_t>::max() ||
      f[20]>std::numeric_limits<std::uint32_t>::max() ||
      f[21]>std::numeric_limits<std::uint32_t>::max())
    return std::nullopt;

  const trading_sim::Grc2IdentityV1 identity{f[13],f[14],f[15]};
  const auto frame=read_grc2_frame(grc2_path_,f[16]);
  const auto record=frame ?
      trading_sim::decode_grc2(*frame,identity,f[16]) :
      std::nullopt;
  if (!record) return std::nullopt;
  const trading_sim::Grc2JournalAckV1 ack{
      *record,f[17],f[18],f[19],
      static_cast<std::uint32_t>(f[20]),
      static_cast<std::uint32_t>(f[21])};
  const auto& command=record->command;
  const auto& intent=command.intent;
  const auto& admission_cut=record->ingress;
  const auto& authority=record->source_authority;
  if (!anchor_.verifies_witnessed_ack(ack) ||
      record->prepared_status!=trading_sim::RiskOmsStatusV1::Ready ||
      !record->prospective_token ||
      !same_stream(admission_cut.stream,source.stream) ||
      admission_cut.file.device!=file->device ||
      admission_cut.file.inode!=file->inode ||
      !admission_cut.sequence || !admission_cut.byte_size ||
      report_sequence<=admission_cut.sequence ||
      source.prefix.sequence<admission_cut.sequence ||
      !ingress_.validates_complete_prefix_cut(
          {admission_cut.sequence,admission_cut.byte_size,
           admission_cut.prefix_crc32}) ||
      authority.manifest_generation!=manifest_.generation() ||
      authority.manifest_device!=manifest_file.first ||
      authority.manifest_inode!=manifest_file.second ||
      authority.manifest_checksum!=manifest_.checksum() ||
      authority.registry_device!=cut->device ||
      authority.registry_inode!=cut->inode ||
      authority.registry_byte_size!=cut->byte_size ||
      authority.registry_prefix_crc32!=cut->prefix_crc32 ||
      authority.manifest_path_hash!=f[44] ||
      authority.registry_path_hash!=f[45] ||
      f[1]!=intent.intent_id || f[2]!=intent.tenant_id ||
      f[3]!=intent.account_id || f[4]!=command.order_id ||
      f[5]!=command.order_revision || f[6]!=command.reservation_id ||
      f[7]!=intent.venue_id || f[8]!=intent.instrument_id ||
      f[9]!=intent.open_quantity_lots ||
      f[10]!=record->prospective_token ||
      f[11]!=static_cast<std::uint8_t>(intent.side) ||
      f[12]!=std::bit_cast<std::uint64_t>(intent.limit_price_ticks) ||
      f[22]!=command.risk_command_id ||
      f[23]!=command.oms_command_id ||
      intent.risk_admission_token!=0)
    return std::nullopt;

  const auto index=static_cast<std::size_t>(f[26]-1);
  std::optional<strategy_sim::DurableCandidateReceiptV1> candidate;
  std::optional<strategy_sim::PromotedRouteEvidenceV1> promoted_evidence;
  std::optional<strategy_sim::CommonPluginRouteEvidenceV1> common_evidence;
  const bool recovered_candidate=requires_live && recovery_history_ &&
      (witnessed_pending_fill || report_sequence<=source.prefix.sequence) &&
      source.prefix.sequence<=recovery_source_sequence_;
  const auto read_recovered_promoted=[&]()
      ->std::optional<strategy_sim::PromotedRouteEvidenceV1> {
    if (!promotion_recovery_history_ || !live_candidates_ ||
        !live_candidates_->recovered_history ||
        !live_candidates_->promotion_binding ||
        !live_candidates_->promotion_recovered_history) return std::nullopt;
    const auto& live=*live_candidates_;
    const auto raw=strategy_sim::DurableQuoteDecisionV1::
        read_recovered_history_prefix(live.decision_path,live.config,
            reference_.evidence(),*live.recovered_history);
    const auto promotion=strategy_sim::DurablePluginDecisionV1::
        read_recovered_history_prefix(live.promotion_path,
            *live.promotion_binding,*live.promotion_recovered_history);
    if (!raw || !promotion || !live.recovered_history->writer_active() ||
        !live.promotion_recovered_history->writer_active()) return std::nullopt;
    return strategy_sim::read_recovered_route_evidence_v1(
        *raw,*promotion,live.config,f[26]);
  };
  const auto read_common=[&]()
      ->std::optional<strategy_sim::CommonPluginRouteEvidenceV1> {
    return this->common_evidence(plan_id,f[26]);
  };
  if (common) {
    common_evidence=read_common();
    if (!common_evidence ||
        common_evidence->common_plugin_fingerprint!=f[47])
      return std::nullopt;
    candidate=common_evidence->decision;
  } else if (promoted) {
    if (recovered_candidate) {
      promoted_evidence=read_recovered_promoted();
    } else if (live_candidates_ &&
               live_candidates_->promotion_binding) {
      const auto retained=promoted_proofs_.find(plan_id);
      if (retained!=promoted_proofs_.end())
        promoted_evidence=strategy_sim::read_promoted_route_evidence_v1(
            live_candidates_->promotion_path,
            *live_candidates_->promotion_binding,live_candidates_->config,
            live_candidates_->reference_path,retained->second.promotion,
            retained->second.raw);
    }
    if (!promoted_evidence ||
        promoted_evidence->promotion_fingerprint!=f[47]) return std::nullopt;
    candidate=promoted_evidence->decision;
  } else if (recovered_candidate) {
    const auto saved=recovery_history_->candidate(index);
    if (!saved || f[28]!=saved->receipt_fingerprint) return std::nullopt;
    const auto& history_source=recovery_history_->source();
    candidate=strategy_sim::DurableCandidateReceiptV1{
        history_source.path,history_source.device,history_source.inode,
        saved->record_index,saved->frame_crc,history_source.reference_cut,saved->intent};
  } else {
    candidate=candidate_receipt(plan_id,index);
  }
  const auto& reference=reference_.evidence();
  if (!candidate ||
      !same_intent(candidate->intent,intent) ||
      !reference_matches(reference,*candidate,intent) ||
      !market_reference::DurableMarketReferenceV1::verify_current(reference_))
    return std::nullopt;
  if (f[24]!=candidate->device || f[25]!=candidate->inode ||
      f[26]!=candidate->record_index ||
      f[27]!=candidate->frame_crc ||
      f[28]!=strategy_sim::candidate_receipt_fingerprint(*candidate) ||
      f[29]!=reference.publication_sequence ||
      f[30]!=reference.device || f[31]!=reference.inode ||
      f[32]!=reference.byte_length || f[33]!=reference.prefix_crc ||
      f[42]!=trading_sim::grc2_path_hash_v1(candidate->path) ||
      f[43]!=trading_sim::grc2_path_hash_v1(reference.path))
    return std::nullopt;
  // In the private process-backed V3 path there is no callback, write
  // or handoff between these two full Plan reads. Keep all intervening
  // source and anchor checks. Only the final matching Unknown may release
  // this result. Candidate binding and committed resolution run separately.
  const bool active_report=active_unknown && ready.version==3 && decisions_ &&
      !live_candidates_ && !evidence && !witnessed_pending_fill && !recovery_history_ &&
      report_sequence>recovery_source_sequence_ && record->sequence>anchor_.recovery_sequence();
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
  using Pause=detail::Grc2PlanPauseV1;
  if (active_report && detail::grc2_plan_pause.load(std::memory_order_acquire)==
      (report_sequence>source.prefix.sequence ? Pause::Binding : Pause::Resolution)) {
    detail::grc2_plan_pause.store(Pause::Entered,std::memory_order_release);
    while (detail::grc2_plan_pause.load(std::memory_order_acquire)==Pause::Entered)
      std::this_thread::yield();
  }
#endif
  const bool verified=(active_report ? process_store_->completion_link_current() :
                                       unknown(plan_id)==true) &&
      ingress_.validates_complete_prefix_cut(source.prefix) &&
      anchor_.verifies_witnessed_ack(ack);
  // An active report must still do its closing Plan on a failed cross-check.
  // Otherwise concurrent WAL damage could escape range quarantine.
  if (!verified && !active_report) return std::nullopt;
  if (common) {
    const auto after=read_common();
    if (!after || !same_common_evidence(*after,*common_evidence))
      return std::nullopt;
  } else if (promoted && !recovered_candidate) {
    const auto retained=promoted_proofs_.find(plan_id);
    if (retained==promoted_proofs_.end() || !live_candidates_ ||
        !live_candidates_->promotion_binding) return std::nullopt;
    const auto after=strategy_sim::read_promoted_route_evidence_v1(
        live_candidates_->promotion_path,
        *live_candidates_->promotion_binding,live_candidates_->config,
        live_candidates_->reference_path,retained->second.promotion,
        retained->second.raw);
    if (!after || !same_promoted_evidence(*after,*promoted_evidence))
      return std::nullopt;
  } else if (promoted) {
    const auto after=read_recovered_promoted();
    if (!after || !same_promoted_evidence(*after,*promoted_evidence))
      return std::nullopt;
  }
  // For V3, close the owner decision, current reference and source checks
  // after the ingress and anchor reads. matches() also compares the registry
  // bytes with the registered sources, without another capture or fsync.
  const auto evidence_current=[&] {
    return (decisions_ ? decisions_->verifies_candidate(*candidate) : ready.version!=3) &&
        market_reference::DurableMarketReferenceV1::verify_current(reference_) &&
        (ready.version!=3 || manifest_.matches(registry_));
  };
  if (evidence) {
    if (!decisions_ && !recovered_candidate && !common)
      return std::nullopt;
    auto gro2=capture_unknown(plan_id);
    if (!gro2 || gro2->ready.fields!=f || gro2->ready.version!=ready.version ||
        !ingress_.validates_complete_prefix_cut(source.prefix) ||
        !anchor_.verifies_witnessed_ack(ack) || !evidence_current())
      return std::nullopt;
    evidence->emplace(Grc2SettlementRouteEvidenceV1{ack,std::move(*gro2),*candidate});
  } else {
    // A rejected receipt must not suppress the final WAL quarantine.
    const bool verified_route=verified && (ready.version!=3 || evidence_current());
    ems::Gro2RecordV1 current;
    if (read_plan(plan_id,current)!=PlanStatus::Unknown || !verified_route ||
        current.version!=ready.version || current.fields!=ready.fields)
      return std::nullopt;
  }
  if (common) {
    const auto after=read_common();
    if (!after || !same_common_evidence(*after,*common_evidence)) {
      if (evidence) evidence->reset();
      return std::nullopt;
    }
  } else if (promoted && recovered_candidate) {
    const auto after=read_recovered_promoted();
    if (!after || !same_promoted_evidence(*after,*promoted_evidence)) {
      if (evidence) evidence->reset();
      return std::nullopt;
    }
  }
  return ems::RoutePlanV1{f[0],f[1],f[2],f[3],f[4],f[5],f[6],f[7],f[8],
      f[9],f[10],static_cast<contracts::Side>(f[11]),
      std::bit_cast<std::int64_t>(f[12]),f[46]};
}

} // namespace gtrader::execution_projection

#include <gtrader/execution_projection/grc2_commit_gate_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <limits>
#include <tuple>

namespace gtrader::execution_projection {
namespace {
bool same_stream(const execution::IngressStreamV1& a,
                 const execution::IngressStreamV1& b) noexcept {
  return std::tie(a.tenant_id,a.producer_id,a.partition_key,a.epoch)==
         std::tie(b.tenant_id,b.producer_id,b.partition_key,b.epoch);
}
bool same_source(const execution::AsyncIngressSourceCutV1& a,
                 const execution::AsyncIngressSourceCutV1& b) noexcept {
  return same_stream(a.stream,b.stream) &&
         a.file.device==b.file.device && a.file.inode==b.file.inode &&
         a.prefix.sequence==b.prefix.sequence &&
         a.prefix.byte_size==b.prefix.byte_size &&
         a.prefix.crc32==b.prefix.crc32;
}
std::uint32_t crc_update(std::uint32_t running,
                         const trading_sim::Grc2FrameV1& frame) noexcept {
  for (const auto byte:frame) {
    running^=byte;
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(running&1U);
      running=(running>>1U)^(0xedb88320U&mask);
    }
  }
  return running;
}
std::uint32_t frame_crc(const trading_sim::Grc2FrameV1& frame) noexcept {
  std::uint32_t value{};
  for (std::size_t at=frame.size()-8;at<frame.size()-4;++at)
    value=(value<<8U)|frame[at];
  return value;
}
bool result_matches(const trading_sim::Grc2RecordV1& record,
                    const trading_sim::RiskOmsResultV1& result) noexcept {
  if (record.prepared_status==trading_sim::RiskOmsStatusV1::Ready)
    return result.status==trading_sim::RiskOmsStatusV1::Applied &&
           result.admission && result.hold &&
           result.admission->token==record.prospective_token &&
           result.admission->command_id==record.command.risk_command_id &&
           result.hold->order==record.command.order_id &&
           result.hold->revision==record.command.order_revision &&
           result.hold->lots==record.command.intent.open_quantity_lots &&
           result.hold->route==oms::Route::External;
  return result.status==record.prepared_status && !result.admission &&
         !result.hold;
}
} // namespace

Grc2GateInitStatusV1 Grc2CommitGateV1::initialize() noexcept {
  if (initialized_) return Grc2GateInitStatusV1::AlreadyInitialized;
  if (!trading_sim::valid_grc2_journal_binding(binding_) ||
      !(binding_.predecessor==frozen_predecessor_))
    return Grc2GateInitStatusV1::InvalidBinding;
  const auto fingerprint=state_.preload_fingerprint(
      binding_.identity.partition,binding_.identity.epoch);
  if (!fingerprint) return Grc2GateInitStatusV1::WrongThread;
  if (*fingerprint!=binding_.identity.preload_fingerprint ||
      state_.grc1_compatible() || !state_.causal_transition_frozen_)
    return Grc2GateInitStatusV1::StateMismatch;
  if (storage_.config_.binding!=binding_ ||
      !projection_.matches_genesis(binding_.ingress_genesis))
    return Grc2GateInitStatusV1::SourceMismatch;
  if (!storage_.owner_ready())
    return Grc2GateInitStatusV1::StorageUnavailable;
  if (!storage_.recovered_grc2().empty() ||
      !storage_.recovered_ingress().empty())
    return Grc2GateInitStatusV1::RecoveryRequired;
  owner_=std::this_thread::get_id();
  initialized_=true;
  return Grc2GateInitStatusV1::Ready;
}

bool Grc2CommitGateV1::resume_recovered(
    std::span<const trading_sim::Grc2JournalAckV1> recovered) noexcept {
  if (initialized_ || faulted_ ||
      !trading_sim::valid_grc2_journal_binding(binding_) ||
      !(binding_.predecessor==frozen_predecessor_) ||
      !state_.causal_transition_frozen_ ||
      storage_.config_.binding!=binding_ ||
      !storage_.owner_ready() ||
      recovered.size()!=storage_.recovered_grc2().size()) {
    fail();
    return false;
  }
  const auto fingerprint=state_.preload_fingerprint(
      binding_.identity.partition,binding_.identity.epoch);
  if (!fingerprint || *fingerprint!=binding_.identity.preload_fingerprint) {
    fail();
    return false;
  }
  for (const auto& ack:recovered) {
    const auto frame=trading_sim::encode_grc2(ack.record);
    if (!frame || ack.record.identity!=binding_.identity ||
        !(ack.record.predecessor==binding_.predecessor) ||
        !(ack.record.source_authority==binding_.source_authority) ||
        ack.record.sequence!=next_sequence_ ||
        byte_cut_>std::numeric_limits<std::uint64_t>::max()-frame->size() ||
        ack.byte_cut!=byte_cut_+frame->size() ||
        !ack.device || !ack.inode ||
        (file_device_ && (ack.device!=file_device_ ||
                          ack.inode!=file_inode_)) ||
        ack.frame_crc!=frame_crc(*frame) ||
        ack.prefix_crc!=~crc_update(crc_running_,*frame) ||
        next_sequence_==std::numeric_limits<std::uint64_t>::max()) {
      fail();
      return false;
    }
    crc_running_=crc_update(crc_running_,*frame);
    byte_cut_=ack.byte_cut;
    file_device_=ack.device;
    file_inode_=ack.inode;
    ++next_sequence_;
  }
  owner_=std::this_thread::get_id();
  initialized_=true;
  return true;
}

bool Grc2CommitGateV1::ready_from_recovered_source(
    const AsyncPartitionStorageOwnerV1& storage,
    const AppliedIngressProjectionV1& projection) const noexcept {
  if (!ready_for(storage,projection)) return false;
  const auto cuts=storage.recovered_source_cuts();
  const auto applied=projection.applied_cut();
  return !cuts.empty() && applied && same_source(cuts.back(),applied->source);
}

bool Grc2CommitGateV1::ready_from_applied_source(
    const AsyncPartitionStorageOwnerV1& storage,
    const AppliedIngressProjectionV1& projection) const noexcept {
  return ready_for(storage,projection) && projection.applied_cut().has_value();
}

bool Grc2CommitGateV1::matches_current_cut(
    const std::optional<AppliedIngressCutV1>& cut,
    trading_sim::Grc2IngressCutV1& ingress) const noexcept {
  const auto current=projection_.applied_cut();
  if (!cut) {
    if (current || !projection_.matches_genesis(binding_.ingress_genesis))
      return false;
    ingress=binding_.ingress_genesis;
    return true;
  }
  if (!current || cut->generation!=current->generation ||
      cut->issuer_id!=current->issuer_id ||
      !same_source(cut->source,current->source)) return false;
  const auto& source=cut->source;
  if (!same_stream(source.stream,binding_.ingress_genesis.stream) ||
      source.file.device!=binding_.ingress_genesis.file.device ||
      source.file.inode!=binding_.ingress_genesis.file.inode ||
      !source.prefix.sequence || !source.prefix.byte_size) return false;
  ingress={source.stream,source.file,source.prefix.sequence,
           source.prefix.byte_size,source.prefix.crc32};
  return true;
}

Grc2GateSubmitResultV1 Grc2CommitGateV1::submit(
    const trading_sim::RiskOmsCommandV1& command,
    std::optional<AppliedIngressCutV1> cut) noexcept {
  if (!initialized_ || faulted_)
    return {Grc2GateSubmitStatusV1::Faulted,{},{}};
  if (owner_!=std::this_thread::get_id())
    return {Grc2GateSubmitStatusV1::WrongThread,
            trading_sim::RiskOmsStatusV1::WrongThread,{}};
  if (!storage_.owner_ready())
    return {Grc2GateSubmitStatusV1::Faulted,{},{}};
  runtime::HotPathIoScopeV1 scope;
  if (pending_)
    return {Grc2GateSubmitStatusV1::Busy,
            pending_->record.prepared_status,{}};
  if (const auto original=state_.original_result_for(command)) {
    Grc2GateSubmitResultV1 replay{
        Grc2GateSubmitStatusV1::Replay,original->status,original};
    trading_sim::Grc2IngressCutV1 ingress{};
    if (cut && original->status==trading_sim::RiskOmsStatusV1::Applied &&
        original->hold && original->hold->route==oms::Route::External &&
        !storage_.stopping() && !storage_.ingress_handoff_pending() &&
        !state_.unbound_correction_applied_ && matches_current_cut(cut,ingress)) {
      const auto hold=state_.hold_view(command.intent.tenant_id,command.reservation_id);
      if (hold && hold->route==oms::Route::External &&
          hold->order==command.order_id && hold->revision==command.order_revision)
        replay.replay_reservation=Grc2ReplayReservationV1{
            command.reservation_id,*hold,ingress,next_sequence_-1};
    }
    return replay;
  }
  const auto prepared=state_.prepare_causal(command);
  if (!prepared.recordable())
    return {Grc2GateSubmitStatusV1::Unrecordable,prepared.status(),{}};
  trading_sim::Grc2IngressCutV1 ingress{};
  if (!matches_current_cut(cut,ingress))
    return {Grc2GateSubmitStatusV1::StaleCut,prepared.status(),{}};
  if (next_sequence_==std::numeric_limits<std::uint64_t>::max()) {
    fail();
    return {Grc2GateSubmitStatusV1::Faulted,prepared.status(),{}};
  }
  const trading_sim::Grc2RecordV1 record{
      binding_.identity,next_sequence_,binding_.predecessor,ingress,
      binding_.source_authority,command,prepared.status(),
      prepared.prospective_token().value_or(0)};
  if (!trading_sim::encode_grc2(record)) {
    fail();
    return {Grc2GateSubmitStatusV1::Faulted,prepared.status(),{}};
  }
  const auto submitted=storage_.try_submit_grc2(record);
  if (submitted==PartitionStorageSubmitStatusV1::Backpressure)
    return {Grc2GateSubmitStatusV1::Backpressure,prepared.status(),{}};
  if (submitted!=PartitionStorageSubmitStatusV1::Accepted) {
    fail();
    return {Grc2GateSubmitStatusV1::Faulted,prepared.status(),{}};
  }
  pending_=Pending{record,prepared};
  return {Grc2GateSubmitStatusV1::TransportAccepted,prepared.status(),{}};
}

Grc2GateCompletionResultV1 Grc2CommitGateV1::on_completion(
    const PartitionStorageCompletionV1& completion) noexcept {
  if (!initialized_ || faulted_) return {};
  if (owner_!=std::this_thread::get_id())
    return {Grc2GateCompletionStatusV1::WrongThread,{},{},{}};
  runtime::HotPathIoScopeV1 scope;
  if (completion.kind!=PartitionStorageRequestKindV1::CausalCommand)
    return {Grc2GateCompletionStatusV1::Ignored,{},{},{}};
  if (!storage_.consume_polled_causal(completion))
    return {Grc2GateCompletionStatusV1::Ignored,{},{},{}};
  if (!pending_ || completion.request_id!=
          pending_->record.command.risk_command_id) {
    fail();
    return {};
  }
  if (completion.status==PartitionStorageCompletionStatusV1::CausalStaleCut &&
      !completion.causal_ack) {
    pending_.reset();
    return {Grc2GateCompletionStatusV1::RetryCut,{},{},{}};
  }
  if (completion.status!=PartitionStorageCompletionStatusV1::CausalDurable ||
      !completion.causal_ack) {
    fail();
    return {};
  }
  const auto& ack=*completion.causal_ack;
  const auto frame=trading_sim::encode_grc2(pending_->record);
  const auto ack_frame=trading_sim::encode_grc2(ack.record);
  if (!frame || !ack_frame || *frame!=*ack_frame ||
      ack.record.sequence!=next_sequence_ ||
      byte_cut_>std::numeric_limits<std::uint64_t>::max()-frame->size() ||
      ack.byte_cut!=byte_cut_+frame->size() ||
      !ack.device || !ack.inode ||
      (file_device_ && (ack.device!=file_device_ ||
                        ack.inode!=file_inode_)) ||
      ack.frame_crc!=frame_crc(*frame) ||
      ack.prefix_crc!=~crc_update(crc_running_,*frame)) {
    fail();
    return {};
  }
  const auto business=state_.apply(pending_->prepared);
  if (!result_matches(pending_->record,business)) {
    fail();
    return {};
  }
  crc_running_=crc_update(crc_running_,*frame);
  byte_cut_=ack.byte_cut;
  file_device_=ack.device;
  file_inode_=ack.inode;
  ++next_sequence_;
  pending_.reset();
  std::optional<Grc2RoutePermitV1> permit;
  if (ack.record.prepared_status==trading_sim::RiskOmsStatusV1::Ready &&
      business.status==trading_sim::RiskOmsStatusV1::Applied &&
      business.admission && business.hold)
    permit.emplace(Grc2RoutePermitV1(
        ack,*business.admission,*business.hold));
  return {Grc2GateCompletionStatusV1::BusinessApplied,business,ack,permit};
}

PartitionStorageSubmitStatusV1 Grc2CommitGateV1::submit_correction(
    const execution::ExecutionCorrectionV2& event,std::uint64_t risk_token) noexcept {
  using Submit=PartitionStorageSubmitStatusV1;
  if (owner_!=std::this_thread::get_id()) return Submit::WrongThread;
  if (!initialized_ || faulted_ || !storage_.owner_ready()) return Submit::NotReady;
  if (pending_ || storage_.ingress_handoff_pending()) return Submit::Backpressure;
  runtime::HotPathIoScopeV1 scope;
  trading_sim::Grc2IngressCutV1 cut{};
  if (!risk_token || !matches_current_cut(projection_.applied_cut(),cut))
    return Submit::Invalid;
  const auto prepared=state_.prepare_correction(event,risk_token);
  if (prepared.status()!=trading_sim::CorrectionApplyStatusV1::Ready &&
      prepared.status()!=trading_sim::CorrectionApplyStatusV1::Replay)
    return Submit::Invalid;
  return storage_.try_submit_correction(event,cut,projection_.authority_generation());
}

ApplyIngressResultV1 Grc2CommitGateV1::on_correction_completion(
    std::uint64_t event_id) noexcept {
  if (owner_!=std::this_thread::get_id())
    return {ApplyIngressStatusV1::WrongThread,{},{}};
  runtime::HotPathIoScopeV1 scope;
  const auto& polled=storage_.handoff_polled_;
  if (!polled || polled->request_id!=event_id ||
      polled->kind!=PartitionStorageRequestKindV1::CorrectionIngress)
    return {ApplyIngressStatusV1::Unavailable,{},{}};
  const auto completion=*polled;
  using Status=PartitionStorageCompletionStatusV1;
  if (completion.revocation) {
    if (!projection_.revoke_authority(*completion.revocation)) fail();
    if (!storage_.finish_handoff(event_id,false)) fail();
    return {ApplyIngressStatusV1::RevokedCredential,{},{}};
  }
  if (completion.status!=Status::IngressApplied) {
    if (!storage_.finish_handoff(event_id,false)) fail();
    return {completion.status==Status::IngressReplay ? ApplyIngressStatusV1::Replay :
              ApplyIngressStatusV1::Unavailable,{},projection_.applied_cut()};
  }
  if (!completion.resolved || !completion.correction_evidence ||
      !storage_.claim_handoff()) {
    if (!storage_.finish_handoff(event_id,false)) fail();
    return {ApplyIngressStatusV1::Unavailable,{},{}};
  }
  const auto applied=projection_.apply(*completion.resolved,completion.authority_generation,
                                       completion.correction_evidence);
  if (applied.status==ApplyIngressStatusV1::Applied)
    state_.unbound_correction_applied_=false;
  if (!storage_.finish_handoff(event_id,applied.status==ApplyIngressStatusV1::Applied))
    fail();
  return applied;
}

Grc2PositionQueryResultV1 Grc2CommitGateV1::query_position(
    risk::QuantityRiskScopeV1 scope,
    std::optional<AppliedIngressCutV1> expected_cut) const noexcept {
  if (owner_!=std::this_thread::get_id())
    return {Grc2PositionQueryStatusV1::WrongThread,{}};
  if (!initialized_ || faulted_)
    return {Grc2PositionQueryStatusV1::NotReady,{}};
  if (!storage_.owner_ready() || storage_.stopping())
    return {Grc2PositionQueryStatusV1::SourceUnavailable,{}};
  if (pending_ || storage_.ingress_handoff_pending())
    return {Grc2PositionQueryStatusV1::Pending,{}};
  // Volatile corrections invalidate the recovered publication evidence.
  if (state_.unbound_correction_applied_)
    return {Grc2PositionQueryStatusV1::SourceUnavailable,{}};
  runtime::HotPathIoScopeV1 scope_guard;

  const auto current_cut=expected_cut ? expected_cut : projection_.applied_cut();
  if (!current_cut)
    return {Grc2PositionQueryStatusV1::SourceUnavailable,{}};
  trading_sim::Grc2IngressCutV1 ingress{};
  if (!matches_current_cut(current_cut,ingress))
    return {Grc2PositionQueryStatusV1::StaleCut,{}};
  if (!state_.has_position_record(scope.tenant_id,scope.account_id,
                                  scope.instrument_id))
    return {Grc2PositionQueryStatusV1::UnknownPosition,{}};
  const auto lots=state_.position_lots(scope.tenant_id,scope.account_id,
                                       scope.instrument_id);
  if (!lots) return {Grc2PositionQueryStatusV1::NotReady,{}};
  Grc2PositionSnapshotV1 snapshot{};
  snapshot.position_lots=*lots;
  snapshot.applied_ingress_cut=*current_cut;
  snapshot.identity=binding_.identity;
  snapshot.predecessor=frozen_predecessor_;
  snapshot.grc2_sequence=next_sequence_-1;
  snapshot.grc2_byte_size=byte_cut_;
  snapshot.grc2_device=file_device_;
  snapshot.grc2_inode=file_inode_;
  snapshot.grc2_prefix_crc32=~crc_running_;
  if (projection_.correction_snapshot_) {
    snapshot.scope=Grc2PositionSnapshotScopeV1::SingleIngressGrc2WithVerifiedCorrections;
    snapshot.corrections=projection_.correction_snapshot_;
  }
  return {Grc2PositionQueryStatusV1::Available,snapshot};
}

} // namespace gtrader::execution_projection

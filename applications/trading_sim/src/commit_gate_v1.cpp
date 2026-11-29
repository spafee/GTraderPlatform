#include <gtrader/trading_sim/commit_gate_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <limits>
#include <stdexcept>

namespace gtrader::trading_sim {
namespace {
std::atomic<std::uint64_t> next_gate_instance{1};
std::uint32_t crc_update(std::uint32_t running,
                         const Grc1FrameV1& frame) noexcept {
  for (const auto byte:frame) {
    running^=byte;
    for (int bit=0;bit<8;++bit) {
      const auto mask=0U-(running&1U);
      running=(running>>1U)^(0xedb88320U&mask);
    }
  }
  return running;
}

std::uint32_t frame_crc(const Grc1FrameV1& frame) noexcept {
  std::uint32_t value{};
  for (std::size_t at=180;at<184;++at) value=(value<<8)|frame[at];
  return value;
}
bool result_matches(const Grc1RecordV1& record,
                    const RiskOmsResultV1& result) noexcept {
  if (record.prepared_status==RiskOmsStatusV1::Ready)
    return result.status==RiskOmsStatusV1::Applied && result.admission &&
           result.hold &&
           result.admission->token==record.prospective_token &&
           result.admission->command_id==record.command.risk_command_id &&
           result.hold->order==record.command.order_id &&
           result.hold->revision==record.command.order_revision &&
           result.hold->lots==record.command.intent.open_quantity_lots &&
           result.hold->route==oms::Route::External;
  return result.status==record.prepared_status && !result.admission &&
         !result.hold;
}
}

std::uint64_t CommitGateV1::next_instance_id() noexcept {
  auto current=next_gate_instance.load(std::memory_order_relaxed);
  while (current!=std::numeric_limits<std::uint64_t>::max()) {
    if (next_gate_instance.compare_exchange_weak(current,current+1,
            std::memory_order_relaxed)) return current;
  }
  return 0;
}
PreallocatedRiskOmsV1& CommitGateV1::require_state(
    const std::shared_ptr<PreallocatedRiskOmsV1>& state) {
  if (!state) throw std::invalid_argument("CommitGate state is null");
  return *state;
}
Grc1WorkerPortV1 CommitGateV1::require_worker(
    const std::shared_ptr<AsyncRiskOmsJournalWorkerV1>& worker) {
  if (!worker) throw std::invalid_argument("CommitGate worker is null");
  return make_grc1_worker_port(*worker);
}

Grc1WorkerPortV1 make_grc1_worker_port(
    AsyncRiskOmsJournalWorkerV1& worker) noexcept {
  return {
      &worker,
      [](void* context) noexcept {
        return static_cast<AsyncRiskOmsJournalWorkerV1*>(context)->identity();
      },
      [](void* context) noexcept {
        return static_cast<AsyncRiskOmsJournalWorkerV1*>(context)->
            file_identity();
      },
      [](void* context) noexcept {
        return static_cast<AsyncRiskOmsJournalWorkerV1*>(context)->recovered();
      },
      [](void* context,const Grc1RecordV1& record) noexcept {
        return static_cast<AsyncRiskOmsJournalWorkerV1*>(context)->
            try_reserve(record);
      },
      [](void* context) noexcept {
        static_cast<AsyncRiskOmsJournalWorkerV1*>(context)->
            publish_reserved();
      },
      [](void* context) noexcept {
        return static_cast<AsyncRiskOmsJournalWorkerV1*>(context)->try_poll();
      },
      [](void* context) noexcept {
        return static_cast<AsyncRiskOmsJournalWorkerV1*>(context)->
            try_poll_error();
      },
      [](void* context) noexcept {
        return static_cast<AsyncRiskOmsJournalWorkerV1*>(context)->
            operational();
      }};
}

std::optional<RouteClaimLeaseV1> CommitGateV1::acquire_route_claim()
    const noexcept {
  auto& state=state_.route_claim_state_;
  auto current=state.load(std::memory_order_acquire);
  while ((current&PreallocatedRiskOmsV1::kRouteFrozen)==0 &&
         current<PreallocatedRiskOmsV1::kRouteFrozen-1) {
    if (state.compare_exchange_weak(current,current+1,
            std::memory_order_acq_rel))
      return RouteClaimLeaseV1(&state);
  }
  return std::nullopt;
}

std::optional<RouteClaimLeaseV1> CommitGateV1::try_route_claim(
    const VerifiedRiskOmsCutV1& cut) const noexcept {
  if (!operational_for(cut)) return std::nullopt;
  auto lease=acquire_route_claim();
  if (!lease || !operational_for(cut)) return std::nullopt;
  return lease;
}

std::optional<RouteClaimLeaseV1> CommitGateV1::try_route_claim(
    const ReplayedRiskOmsReceiptV1& receipt) const noexcept {
  if (!operational_for(receipt)) return std::nullopt;
  auto lease=acquire_route_claim();
  if (!lease || !operational_for(receipt)) return std::nullopt;
  return lease;
}

CommitGateInitStatusV1 CommitGateV1::initialize() noexcept {
  if (initialized_) return CommitGateInitStatusV1::AlreadyInitialized;
  if (!instance_id_) {
    fail();
    return CommitGateInitStatusV1::InvalidPort;
  }
  if (!port_.identity || !port_.file_identity || !port_.recovered ||
      !port_.reserve || !port_.publish_reserved ||
      !port_.poll_ack || !port_.poll_error || !port_.operational) {
    fail();
    return CommitGateInitStatusV1::InvalidPort;
  }
  const auto fingerprint=state_.preload_fingerprint(partition_,epoch_);
  if (!fingerprint) return CommitGateInitStatusV1::WrongThread;
  owner_=std::this_thread::get_id();
  if (!state_.pristine_for_replay()) {
    fail();
    return CommitGateInitStatusV1::StateNotPristine;
  }
  const auto identity=port_.identity(port_.context);
  const auto file_identity=port_.file_identity(port_.context);
  if (identity.partition!=partition_ || identity.epoch!=epoch_ ||
      identity.preload_fingerprint!=*fingerprint ||
      !file_identity.device || !file_identity.inode) {
    fail();
    return CommitGateInitStatusV1::ConfigMismatch;
  }
  file_device_=file_identity.device;
  file_inode_=file_identity.inode;
  const auto entries=port_.recovered(port_.context);
  for (const auto& entry:entries) {
    const auto& record=entry.record;
    const auto frame=encode_grc1(record);
    if (!frame || record.identity!=identity ||
        record.sequence!=next_sequence_ ||
        last_cut_>std::numeric_limits<std::uint64_t>::max()-frame->size() ||
        entry.byte_cut!=last_cut_+frame->size() ||
        entry.device!=file_device_ || entry.inode!=file_inode_ ||
        entry.frame_crc!=frame_crc(*frame) ||
        entry.prefix_crc!=~crc_update(crc_running_,*frame)) {
      fail();
      return CommitGateInitStatusV1::ReplayMismatch;
    }
    const auto prepared=state_.prepare(record.command);
    const auto token=prepared.prospective_token().value_or(0);
    if (!prepared.recordable() ||
        prepared.status()!=record.prepared_status ||
        token!=record.prospective_token) {
      fail();
      return CommitGateInitStatusV1::ReplayMismatch;
    }
    const auto applied=state_.apply(prepared);
    if (!result_matches(record,applied)) {
      fail();
      return CommitGateInitStatusV1::ReplayMismatch;
    }
    crc_running_=crc_update(crc_running_,*frame);
    last_cut_=entry.byte_cut;
    file_device_=entry.device;
    file_inode_=entry.inode;
    if (next_sequence_==std::numeric_limits<std::uint64_t>::max()) {
      fail();
      return CommitGateInitStatusV1::ReplayMismatch;
    }
    ++next_sequence_;
  }
  initialized_=true;
  return CommitGateInitStatusV1::Ready;
}

CommitGateSubmitResultV1 CommitGateV1::submit(
    const RiskOmsCommandV1& command) noexcept {
  const auto prepared=prepare_submission(command);
  switch (prepared) {
    case CommitGatePrepareStatusV1::Ready:
      publish_prepared();
      return {CommitGateSubmitStatusV1::TransportAccepted,
              last_prepared_status_};
    case CommitGatePrepareStatusV1::RetryLater:
      return {pending_ ? CommitGateSubmitStatusV1::Busy :
              CommitGateSubmitStatusV1::Backpressure,
              last_prepared_status_};
    case CommitGatePrepareStatusV1::Replay:
      return {CommitGateSubmitStatusV1::Replay,last_prepared_status_};
    case CommitGatePrepareStatusV1::Unrecordable:
      return {CommitGateSubmitStatusV1::Unrecordable,last_prepared_status_};
    case CommitGatePrepareStatusV1::WrongThread:
      return {CommitGateSubmitStatusV1::WrongThread,
              RiskOmsStatusV1::WrongThread};
    case CommitGatePrepareStatusV1::Fatal:
      return {CommitGateSubmitStatusV1::Faulted,last_prepared_status_};
  }
  return {CommitGateSubmitStatusV1::Faulted,last_prepared_status_};
}

CommitGatePrepareStatusV1 CommitGateV1::prepare_submission(
    const RiskOmsCommandV1& command) noexcept {
  if (!initialized_ || faulted_)
    return CommitGatePrepareStatusV1::Fatal;
  if (owner_!=std::this_thread::get_id())
    return CommitGatePrepareStatusV1::WrongThread;
  runtime::HotPathIoScopeV1 scope;
  if (pending_) {
    last_prepared_status_=pending_->record.prepared_status;
    return CommitGatePrepareStatusV1::RetryLater;
  }
  if (!state_.grc1_compatible()) {
    last_prepared_status_=RiskOmsStatusV1::CausalCutRequired;
    return CommitGatePrepareStatusV1::Unrecordable;
  }
  const auto prepared=state_.prepare(command);
  last_prepared_status_=prepared.status();
  if (!prepared.recordable()) {
    const auto status=prepared.status();
    return status==RiskOmsStatusV1::Replay ?
        CommitGatePrepareStatusV1::Replay :
        CommitGatePrepareStatusV1::Unrecordable;
  }
  const Grc1RecordV1 record{
      port_.identity(port_.context),next_sequence_,command,
      prepared.status(),prepared.prospective_token().value_or(0)};
  const auto frame=encode_grc1(record);
  if (!frame) {
    fail();
    return CommitGatePrepareStatusV1::Fatal;
  }
  const auto reserved=port_.reserve(port_.context,record);
  if (reserved==Grc1ReserveStatusV1::Backpressure ||
      reserved==Grc1ReserveStatusV1::AlreadyReserved)
    return CommitGatePrepareStatusV1::RetryLater;
  if (reserved!=Grc1ReserveStatusV1::Reserved) {
    fail();
    return CommitGatePrepareStatusV1::Fatal;
  }
  pending_=Pending{record,prepared,frame_crc(*frame),false};
  state_.grc1_pending_=true;
  return CommitGatePrepareStatusV1::Ready;
}

void CommitGateV1::publish_prepared() noexcept {
  if (!pending_ || pending_->published ||
      owner_!=std::this_thread::get_id()) return;
  runtime::HotPathIoScopeV1 scope;
  port_.publish_reserved(port_.context);
  pending_->published=true;
}

CommitGatePollResultV1 CommitGateV1::poll() noexcept {
  if (!initialized_ || faulted_) return {CommitGatePollStatusV1::Faulted,{},{}};
  if (owner_!=std::this_thread::get_id())
    return {CommitGatePollStatusV1::WrongThread,{},{}};
  runtime::HotPathIoScopeV1 scope;
  if (port_.poll_error(port_.context)) {
    fail();
    return {CommitGatePollStatusV1::Faulted,{},{}};
  }
  const auto ack=port_.poll_ack(port_.context);
  if (!pending_) {
    if (ack) {
      fail();
      return {CommitGatePollStatusV1::Faulted,{},{}};
    }
    return {CommitGatePollStatusV1::Idle,{},{}};
  }
  if (!pending_->published) {
    if (ack) {
      fail();
      return {CommitGatePollStatusV1::Faulted,{},{}};
    }
    return {CommitGatePollStatusV1::Pending,{},{}};
  }
  if (!ack) return {CommitGatePollStatusV1::Pending,{},{}};
  const auto& record=pending_->record;
  const auto frame=encode_grc1(record);
  if (!frame || ack->identity!=record.identity ||
      ack->sequence!=record.sequence ||
      ack->prepared_status!=record.prepared_status ||
      ack->prospective_token!=record.prospective_token ||
      ack->frame_crc!=pending_->frame_crc ||
      last_cut_>std::numeric_limits<std::uint64_t>::max()-frame->size() ||
      ack->byte_cut!=last_cut_+frame->size() ||
      ack->device!=file_device_ || ack->inode!=file_inode_ ||
      ack->prefix_crc!=~crc_update(crc_running_,*frame)) {
    fail();
    return {CommitGatePollStatusV1::Faulted,{},{}};
  }
  const auto applied=state_.apply(pending_->prepared);
  if (!result_matches(record,applied)) {
    fail();
    return {CommitGatePollStatusV1::Faulted,{},{}};
  }
  CommitGatePollResultV1 result;
  result.status=CommitGatePollStatusV1::BusinessApplied;
  result.business=applied;
  if (record.prepared_status==RiskOmsStatusV1::Ready)
    result.cut=VerifiedRiskOmsCutV1(
        this,instance_id_,*ack,record.command,*applied.admission,
        *applied.hold);
  crc_running_=crc_update(crc_running_,*frame);
  last_cut_=ack->byte_cut;
  file_device_=ack->device;
  file_inode_=ack->inode;
  if (next_sequence_==std::numeric_limits<std::uint64_t>::max()) {
    fail();
    return {CommitGatePollStatusV1::Faulted,{},{}};
  }
  ++next_sequence_;
  pending_.reset();
  state_.grc1_pending_=false;
  return result;
}

std::optional<Grc1PredecessorCutV1> CommitGateV1::freeze_for_causal()
    noexcept {
  if (!quiescent()) return std::nullopt;
  runtime::HotPathIoScopeV1 scope;
  if (!causal_frozen_) {
    std::uint32_t expected{};
    if (!state_.route_claim_state_.compare_exchange_strong(expected,
            PreallocatedRiskOmsV1::kRouteFrozen,
            std::memory_order_acq_rel)) return std::nullopt;
    state_.causal_transition_frozen_=true;
    causal_frozen_=true;
  }
  return Grc1PredecessorCutV1{
      {file_device_,file_inode_},next_sequence_-1,last_cut_,
      ~crc_running_};
}

std::optional<ReplayedRiskOmsReceiptV1> CommitGateV1::replayed_receipt(
    std::uint64_t sequence) const noexcept {
  if (!initialized_ || faulted_ || owner_!=std::this_thread::get_id() ||
      !sequence) return std::nullopt;
  for (const auto& entry:port_.recovered(port_.context)) {
    const auto& record=entry.record;
    if (record.sequence!=sequence) continue;
    if (record.prepared_status!=RiskOmsStatusV1::Ready ||
        entry.device!=file_device_ || entry.inode!=file_inode_ ||
        entry.byte_cut>last_cut_) return std::nullopt;
    const auto& command=record.command;
    const auto hold=state_.hold_view(command.intent.tenant_id,
                                      command.reservation_id);
    if (!hold || hold->route!=oms::Route::External ||
        hold->order!=command.order_id ||
        hold->revision!=command.order_revision ||
        hold->lots!=command.intent.open_quantity_lots ||
        hold->cancel_pending || hold->cancel_confirmed)
      return std::nullopt;
    const Grc1AckV1 ack{record.identity,record.sequence,
        record.prospective_token,entry.byte_cut,entry.device,entry.inode,
        record.prepared_status,entry.frame_crc,entry.prefix_crc};
    const risk::AdmissionV1 admission{
        record.prospective_token,command.risk_command_id,command.intent};
    return ReplayedRiskOmsReceiptV1(
        this,instance_id_,ack,command,admission,*hold);
  }
  return std::nullopt;
}

} // namespace gtrader::trading_sim

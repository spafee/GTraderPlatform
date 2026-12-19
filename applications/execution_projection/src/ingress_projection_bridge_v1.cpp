#include <gtrader/execution_projection/ingress_projection_bridge_v1.hpp>
#include <gtrader/execution_projection/grc2_route_outbox_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <atomic>
#include <limits>
#include <tuple>

namespace gtrader::execution_projection {
namespace {
bool same_stream(const execution::IngressStreamV1& a,
                 const execution::IngressStreamV1& b) noexcept {
  return std::tie(a.tenant_id,a.producer_id,a.partition_key,a.epoch)==
         std::tie(b.tenant_id,b.producer_id,b.partition_key,b.epoch);
}
bool same_file(const execution::IngressFileIdentityV1& a,
               const execution::IngressFileIdentityV1& b) noexcept {
  return a.device==b.device && a.inode==b.inode;
}
bool same_report(const execution::TradeReportV1& a,
                 const execution::TradeReportV1& b) noexcept {
  const auto& x=a.envelope;
  const auto& y=b.envelope;
  return std::tie(x.event_id,x.tenant_id,x.partition_key,x.producer_id,
                  x.producer_sequence,x.correlation_id,x.causation_id,
                  x.schema_version,a.execution_id,a.order_id,
                  a.order_revision,a.account_id,a.venue_session_id,
                  a.venue_id,a.instrument_id,a.side,a.quantity_lots,
                  a.price_ticks)==
         std::tie(y.event_id,y.tenant_id,y.partition_key,y.producer_id,
                  y.producer_sequence,y.correlation_id,y.causation_id,
                  y.schema_version,b.execution_id,b.order_id,
                  b.order_revision,b.account_id,b.venue_session_id,
                  b.venue_id,b.instrument_id,b.side,b.quantity_lots,
                  b.price_ticks);
}
bool same_trade(const trading_sim::BoundTradeV1& a,
                const trading_sim::BoundTradeV1& b) noexcept {
  return same_report(a.report,b.report) &&
         std::tie(a.route_plan_id,a.expected_venue_session_id,
                  a.risk_token,a.reservation_id)==
         std::tie(b.route_plan_id,b.expected_venue_session_id,
                  b.risk_token,b.reservation_id) &&
         a.source_key.tie()==b.source_key.tie();
}
bool same_completion(const execution::AsyncIngressCompletionV1& a,
                     const execution::AsyncIngressCompletionV1& b) noexcept {
  if (!same_report(a.report,b.report) || a.economic!=b.economic ||
      a.cancel.has_value()!=b.cancel.has_value() ||
      (a.cancel && *a.cancel!=*b.cancel) ||
      a.status!=b.status || a.result.status!=b.result.status ||
      a.result.ack!=b.result.ack ||
      a.result.business_status!=b.result.business_status ||
      !a.cut || !b.cut) return false;
  return same_stream(a.cut->stream,b.cut->stream) &&
         same_file(a.cut->file,b.cut->file) &&
         std::tie(a.cut->prefix.sequence,a.cut->prefix.byte_size,
                  a.cut->prefix.crc32)==
         std::tie(b.cut->prefix.sequence,b.cut->prefix.byte_size,
                  b.cut->prefix.crc32);
}
bool matches_source(const execution::AsyncIngressCompletionV1& completion,
                    bool recovery) noexcept {
  const auto& envelope=completion.cancel ? completion.cancel->envelope :
                                           completion.report.envelope;
  if (!completion.cut || !completion.cut->file.device ||
      !completion.cut->file.inode ||
      !completion.cut->prefix.sequence ||
      !completion.cut->prefix.byte_size ||
      completion.cut->prefix.sequence<envelope.producer_sequence ||
      (!recovery &&
       completion.cut->prefix.sequence!=envelope.producer_sequence)) return false;
  const auto& stream=completion.cut->stream;
  return envelope.valid() && stream.tenant_id==envelope.tenant_id &&
         stream.producer_id==envelope.producer_id &&
         stream.partition_key==envelope.partition_key && stream.epoch;
}
bool matches_plan(const execution::TradeReportV1& report,
                  const ems::RoutePlanV1& plan) noexcept {
  return plan.plan_id && plan.expected_venue_session_id &&
      plan.risk_token && plan.reservation_id && plan.lots &&
      report.envelope.correlation_id==plan.plan_id &&
      report.envelope.tenant_id==plan.tenant_id &&
      report.account_id==plan.account_id &&
      report.order_id==plan.order_id &&
      report.order_revision==plan.order_revision &&
      report.venue_id==plan.venue_id &&
      report.venue_session_id==plan.expected_venue_session_id &&
      report.instrument_id==plan.instrument_id &&
      report.side==plan.side && report.quantity_lots &&
      report.quantity_lots<=plan.lots &&
      contracts::within_positive_limit_v1(plan.side,plan.limit_price_ticks,report.price_ticks);
}
std::uint64_t next_issuer_id() noexcept {
  static std::atomic<std::uint64_t> next{1};
  return next.fetch_add(1,std::memory_order_relaxed);
}
} // namespace

bool ResolvedIngressEventV1::same_correction(
    const ResolvedIngressEventV1& other) const noexcept {
  if (!correction_) return !other.correction_;
  return other.correction_ && correction_->tie()==other.correction_->tie() &&
         correction_risk_token_==other.correction_risk_token_ &&
         correction_oms_command_==other.correction_oms_command_ &&
         correction_publication_==other.correction_publication_;
}

bool ResolvedIngressEventV1::same_authority(
    const ResolvedIngressEventV1& other) const noexcept {
  return resolver_thread_==other.resolver_thread_ &&
         same_completion(completion_,other.completion_) &&
         same_correction(other) &&
         trade_.has_value()==other.trade_.has_value() &&
         (!trade_ || same_trade(*trade_,*other.trade_));
}

std::optional<trading_sim::BoundTradeV1> BackgroundIngressResolverV1::bind_candidate_trade(
    const execution::TradeReportV1& report,
    const execution::AsyncIngressSourceCutV1* witnessed_prefix) const {
  if (!grc2_outbox_ || thread_!=std::this_thread::get_id() ||
      runtime::HotPathIoScopeV1::active()) return std::nullopt;
  const auto plan=witnessed_prefix ? grc2_outbox_->session_bound_unknown_plan(
      report.envelope.correlation_id,*witnessed_prefix,
      report.envelope.producer_sequence,nullptr,true) :
      grc2_outbox_->session_bound_unknown_plan_for_candidate(report.envelope);
  if (!plan || !matches_plan(report,*plan)) return std::nullopt;
  const auto& key=report.envelope;
  return trading_sim::BoundTradeV1{
      report,plan->plan_id,plan->expected_venue_session_id,
      plan->risk_token,plan->reservation_id,
      {key.tenant_id,key.producer_id,key.partition_key,
       grc2_outbox_->ingress_.stream().epoch,key.event_id}};
}

ResolveIngressResultV1 BackgroundIngressResolverV1::resolve(
    const execution::AsyncIngressCompletionV1& completion) const {
  return resolve_impl(completion,false);
}

ResolveIngressResultV1 BackgroundIngressResolverV1::resolve_recovered(
    const execution::AsyncIngressCompletionV1& completion) const {
  return resolve_impl(completion,true);
}

ResolveIngressResultV1 BackgroundIngressResolverV1::resolve_impl(
    const execution::AsyncIngressCompletionV1& completion,bool recovery) const {
  if (thread_!=std::this_thread::get_id() ||
      runtime::HotPathIoScopeV1::active())
    return {ResolveStatusV1::WrongThread,{}};
  if (completion.status==execution::AsyncIngressCompletionStatusV1::Replay)
    return {ResolveStatusV1::Replay,{}};
  if (completion.status==execution::AsyncIngressCompletionStatusV1::Rejected)
    return {ResolveStatusV1::Rejected,{}};
  if (!matches_source(completion,recovery))
    return {ResolveStatusV1::Unavailable,{}};
  if (completion.cancel) {
    execution::TradeReportV1 empty_report{};
    empty_report.envelope=completion.cancel->envelope;
    if (completion.economic ||
        !same_report(completion.report,empty_report) ||
        !completion.cancel->valid() ||
        completion.status!=
            execution::AsyncIngressCompletionStatusV1::CancelConverged ||
        (completion.result.status!=
             execution::IngressAppendStatus::DurableCommitted &&
         completion.result.status!=execution::IngressAppendStatus::Replay) ||
        completion.result.ack!=execution::AckLevel::BusinessApplied ||
        (completion.result.business_status!=execution::AppendStatus::Added &&
         completion.result.business_status!=execution::AppendStatus::Replay) ||
        !cancel_verifier_ ||
        !cancel_verifier_(*completion.cancel,*completion.cut))
      return {ResolveStatusV1::Unavailable,{}};
    return {ResolveStatusV1::Resolved,
            ResolvedIngressEventV1(completion,std::nullopt,thread_)};
  }
  if (completion.economic) {
    if (!outbox_ && !grc2_outbox_)
      return {ResolveStatusV1::Unavailable,{}};
    if (completion.status!=
            execution::AsyncIngressCompletionStatusV1::BusinessApplied ||
        completion.result.status!=execution::IngressAppendStatus::BusinessApplied ||
        completion.result.ack!=execution::AckLevel::BusinessApplied ||
        completion.result.business_status!=execution::AppendStatus::Added)
      return {ResolveStatusV1::Unavailable,{}};
    const auto plan=grc2_outbox_ ?
        grc2_outbox_->session_bound_unknown_plan(
            completion.report.envelope.correlation_id,*completion.cut,
            completion.report.envelope.producer_sequence) :
        outbox_->session_bound_unknown_plan_for_source(
            completion.report.envelope.correlation_id,manifest_,registry_,
            *completion.cut);
    if (!plan || !matches_plan(completion.report,*plan))
      return {ResolveStatusV1::Unavailable,{}};
    const trading_sim::BoundTradeV1 trade{
        completion.report,plan->plan_id,plan->expected_venue_session_id,
        plan->risk_token,plan->reservation_id,
        {completion.cut->stream.tenant_id,
         completion.cut->stream.producer_id,
         completion.cut->stream.partition_key,
         completion.cut->stream.epoch,
         completion.report.envelope.event_id}};
    return {ResolveStatusV1::Resolved,
            ResolvedIngressEventV1(completion,trade,thread_)};
  }
  if (completion.status!=
          execution::AsyncIngressCompletionStatusV1::ClassifiedNoEconomic ||
      completion.result.status!=
          execution::IngressAppendStatus::ClassifiedNonEconomic ||
      completion.result.ack!=execution::AckLevel::BusinessApplied ||
      completion.report.execution_id || completion.report.order_id ||
      completion.report.quantity_lots)
    return {ResolveStatusV1::Unavailable,{}};
  return {ResolveStatusV1::Resolved,
          ResolvedIngressEventV1(completion,std::nullopt,thread_)};
}

AppliedIngressProjectionV1::AppliedIngressProjectionV1(
    trading_sim::PreallocatedRiskOmsV1& state,
    execution::IngressStreamV1 stream,
    execution::IngressFileIdentityV1 file) noexcept
    :state_(state),stream_(stream),file_(file),
     owner_(std::this_thread::get_id()),issuer_id_(next_issuer_id()) {}

std::optional<AppliedIngressCutV1>
AppliedIngressProjectionV1::applied_cut() const noexcept {
  if (owner_!=std::this_thread::get_id() || !last_ || !issuer_id_ ||
      recovering_ || authority_revoked_)
    return std::nullopt;
  return AppliedIngressCutV1{*last_->completion_.cut,generation_,issuer_id_};
}

bool AppliedIngressProjectionV1::begin_recovery() noexcept {
  if (owner_!=std::this_thread::get_id() || recovering_ || last_ ||
      !issuer_id_ || !file_.device || !file_.inode) return false;
  recovering_=true;
  return true;
}

bool AppliedIngressProjectionV1::finish_recovery(
    const trading_sim::Grc2IngressCutV1& final_cut) noexcept {
  if (owner_!=std::this_thread::get_id() || !recovering_ || recovery_group_ ||
      !same_stream(stream_,final_cut.stream) ||
      !same_file(file_,final_cut.file)) return false;
  if (!last_) {
    if (final_cut.sequence || final_cut.byte_size ||
        final_cut.prefix_crc32) return false;
  } else {
    const auto& prefix=last_->completion_.cut->prefix;
    if (final_cut.sequence!=prefix.sequence ||
        final_cut.byte_size!=prefix.byte_size ||
        final_cut.prefix_crc32!=prefix.crc32) return false;
  }
  recovering_=false;
  return true;
}

bool AppliedIngressProjectionV1::matches_genesis(
    const trading_sim::Grc2IngressCutV1& genesis) const noexcept {
  return owner_==std::this_thread::get_id() && !authority_revoked_ &&
         !last_ && issuer_id_ &&
         same_stream(stream_,genesis.stream) &&
         same_file(file_,genesis.file) && !genesis.sequence &&
         !genesis.byte_size && !genesis.prefix_crc32;
}

trading_sim::TradeApplyStatusV1 AppliedIngressProjectionV1::preflight_trade(
    const trading_sim::BoundTradeV1& trade) const noexcept {
  runtime::HotPathIoScopeV1 scope;
  if (owner_!=std::this_thread::get_id() || authority_revoked_ || recovering_)
    return trading_sim::TradeApplyStatusV1::Invalid;
  return state_.prepare_trade(trade).status();
}

ApplyIngressResultV1 AppliedIngressProjectionV1::apply(
    const ResolvedIngressEventV1& event) noexcept {
  // The compatibility path is the initial authority only. It must never
  // silently upgrade a resolver result after the owner has revoked a source.
  return apply(event,1);
}

bool AppliedIngressProjectionV1::revoke_authority(
    const IngressAuthorityRevocationV1& revocation) noexcept {
  if (owner_!=std::this_thread::get_id() || authority_revoked_ ||
      revocation.authority_generation!=authority_generation_.load(
          std::memory_order_acquire) ||
      !same_stream(revocation.stream,stream_) ||
      !same_file(revocation.file,file_) ||
      revocation.authority_generation==std::numeric_limits<std::uint64_t>::max())
    return false;
  authority_revoked_=true;
  authority_generation_.store(revocation.authority_generation+1,
                             std::memory_order_release);
  return true;
}

ApplyIngressResultV1 AppliedIngressProjectionV1::apply(
    const ResolvedIngressEventV1& event,
    std::uint64_t credential_generation,
    const std::shared_ptr<const CausalCorrectionEvidenceV1>& correction_snapshot) noexcept {
  if (owner_!=std::this_thread::get_id() ||
      event.resolver_thread_==owner_)
    return {ApplyIngressStatusV1::WrongThread,{},{}};
  if (authority_revoked_ || !credential_generation ||
      credential_generation!=authority_generation_.load(
          std::memory_order_acquire))
    return {ApplyIngressStatusV1::RevokedCredential,{},{}};
  const auto& completion=event.completion_;
  if (!completion.cut || !issuer_id_ || !file_.device || !file_.inode ||
      !state_.healthy() || !same_stream(completion.cut->stream,stream_) ||
      !same_file(completion.cut->file,file_) ||
      !matches_source(completion,recovering_))
    return {ApplyIngressStatusV1::WrongSource,{},{}};
  const auto& prefix=completion.cut->prefix;
  const auto event_sequence=completion.report.envelope.producer_sequence;
  if (event_sequence==sequence_ && !recovery_group_ && last_ &&
      same_completion(completion,last_->completion_) &&
      event.same_correction(*last_) &&
      event.trade_.has_value()==last_->trade_.has_value() &&
      (!event.trade_ || same_trade(*event.trade_,*last_->trade_)))
    return {ApplyIngressStatusV1::Replay,{},applied_cut()};
  if (sequence_==std::numeric_limits<std::uint64_t>::max() ||
      event_sequence!=sequence_+1 || prefix.byte_size<=byte_size_ ||
      (recovery_group_ &&
       std::tie(prefix.sequence,prefix.byte_size,prefix.crc32)!=
       std::tie(recovery_group_->sequence,recovery_group_->byte_size,
                recovery_group_->crc32)) ||
      generation_==std::numeric_limits<std::uint64_t>::max())
    return {ApplyIngressStatusV1::OutOfOrder,{},{}};
  if (completion.economic) {
    if (!event.trade_) return {ApplyIngressStatusV1::Unavailable,{},{}};
    const auto prepared=state_.prepare_trade(*event.trade_);
    const auto trade_status=state_.apply_trade(prepared);
    if (trade_status==trading_sim::TradeApplyStatusV1::Grc1Pending ||
        trade_status==trading_sim::TradeApplyStatusV1::ClaimInFlight)
      return {ApplyIngressStatusV1::RetryLater,trade_status,{}};
    if (trade_status!=trading_sim::TradeApplyStatusV1::Applied)
      return {ApplyIngressStatusV1::Unavailable,trade_status,{}};
  } else if (completion.cancel) {
    const auto status=
        state_.apply_external_cancel_credential(*completion.cancel);
    if (status==trading_sim::CancelApplyStatusV1::Backpressure)
      return {ApplyIngressStatusV1::RetryLater,{}, {}};
    if (status!=trading_sim::CancelApplyStatusV1::Applied &&
        status!=trading_sim::CancelApplyStatusV1::Replay)
      return {ApplyIngressStatusV1::Unavailable,{}, {}};
  } else if (event.correction_) {
    if ((!recovering_ && !event.correction_publication_) || !event.correction_risk_token_ ||
        !event.correction_oms_command_)
      return {ApplyIngressStatusV1::Unavailable,{},{}};
    runtime::HotPathIoScopeV1 owner_scope;
    const auto prepared=state_.prepare_correction(
        *event.correction_,event.correction_risk_token_);
    if (state_.apply_correction(prepared)!=
        trading_sim::CorrectionApplyStatusV1::Applied)
      return {ApplyIngressStatusV1::Unavailable,{},{}};
  } else if (event.trade_) {
    return {ApplyIngressStatusV1::Unavailable,{},{}};
  }
  sequence_=event_sequence;
  if (correction_snapshot) correction_snapshot_=correction_snapshot;
  ++generation_;
  if (event_sequence==prefix.sequence) {
    byte_size_=prefix.byte_size;
    last_=event;
    recovery_group_.reset();
  } else {
    recovery_group_=prefix;
  }
  return {completion.economic || completion.cancel || event.correction_ ?
              ApplyIngressStatusV1::Applied :
              ApplyIngressStatusV1::ClassifiedNoEconomic,
          completion.economic ? trading_sim::TradeApplyStatusV1::Applied :
                                trading_sim::TradeApplyStatusV1::Invalid,
          applied_cut()};
}

} // namespace gtrader::execution_projection

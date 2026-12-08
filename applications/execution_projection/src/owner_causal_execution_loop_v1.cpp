#include <gtrader/execution_projection/owner_causal_execution_loop_v1.hpp>
#include <gtrader/execution/trade_report_message_v1.hpp>
#include <gtrader/gateway_sim/simulated_gateway_v1.hpp>

#include <limits>
#include <tuple>

namespace gtrader::execution_projection {
namespace {
using Poll=runtime::CompletionPollStatusV1;
using Submit=PartitionStorageSubmitStatusV1;
using Done=PartitionStorageCompletionStatusV1;
using Kind=PartitionStorageRequestKindV1;

bool valid_command(const CausalSimulationCommandV1& command,
                   const execution::IngressStreamV1& stream) noexcept {
  const auto& intent=command.command.intent;
  return command.event.valid() && command.event.tenant_id==stream.tenant_id &&
      command.event.partition_key==stream.partition_key &&
      intent.tenant_id==stream.tenant_id && command.plan_id &&
      command.venue_session_id && command.fill_event_id && command.execution_id &&
      command.fill_lots && command.fill_lots<=intent.open_quantity_lots &&
      command.fill_price_ticks>0 &&
      ((intent.side==contracts::Side::Buy &&
        command.fill_price_ticks<=intent.limit_price_ticks) ||
       (intent.side==contracts::Side::Sell &&
        command.fill_price_ticks>=intent.limit_price_ticks));
}
bool same_envelope(const runtime::EventEnvelopeV1& candidate,
                   const runtime::EventEnvelopeV1& event) noexcept {
  return identity_of(candidate)==identity_of(event) &&
      candidate.producer_sequence==event.producer_sequence &&
      candidate.correlation_id==event.correlation_id &&
      candidate.causation_id==event.causation_id &&
      candidate.schema_version==event.schema_version;
}
bool same_intent(const contracts::ExecutionIntentV1& a,
                 const contracts::ExecutionIntentV1& b) noexcept {
  return std::tie(a.intent_id,a.tenant_id,a.account_id,a.book_id,a.venue_id,
                  a.instrument_id,a.side,a.limit_price_ticks,a.open_quantity_lots,
                  a.risk_admission_token)==
      std::tie(b.intent_id,b.tenant_id,b.account_id,b.book_id,b.venue_id,
               b.instrument_id,b.side,b.limit_price_ticks,b.open_quantity_lots,
               b.risk_admission_token);
}
bool same_risk_command(const trading_sim::RiskOmsCommandV1& a,
                       const trading_sim::RiskOmsCommandV1& b) noexcept {
  return a.risk_command_id==b.risk_command_id &&
      a.oms_command_id==b.oms_command_id && same_intent(a.intent,b.intent) &&
      std::tie(a.order_id,a.order_revision,a.reservation_id)==
          std::tie(b.order_id,b.order_revision,b.reservation_id);
}
}

OwnerCausalExecutionLoopV1::OwnerCausalExecutionLoopV1(
    runtime::InMemoryPartitionExecutorV1& executor,Grc2CommitGateV1& gate,
    AsyncPartitionStorageOwnerV1& storage,
    gateway_sim::AsyncSimulatedGatewayV1& gateway,
    AppliedIngressProjectionV1& projection,
    std::optional<runtime::EventEnvelopeV1> initial_source_event,
    std::span<const CausalSimulationCommandV1> commands,
    std::span<const CausalSimulationCorrectionV1> corrections)
    :executor_(executor),gate_(gate),storage_(storage),gateway_(gateway),
     projection_(projection),
     stream_(storage.route_source(gateway.claim_queue()).value_or(
         execution::IngressStreamV1{})),
     initial_source_event_(initial_source_event),
     trade_bus_(std::array{runtime::MessageBusSubscriptionV2{
         stream_.tenant_id,execution::kTradeReportMessageKindV1,1,
         stream_.partition_key,stream_.producer_id}}),
     loop_(executor,{this,&prepare,&commit},
           std::array{runtime::CompletionPortV1{this,&advance,&drained},
                      runtime::CompletionPortV1{this,&collect_storage,&drained}}),
     phase_(initial_source_event ? Phase::SubmitSource : Phase::Idle) {
  if (!stream_.epoch || (commands.empty() && corrections.empty()) ||
      commands.size()>kMaxCommands || corrections.size()>kMaxCommands-commands.size())
    return;
  if (initial_source_event &&
      (!initial_source_event->valid() ||
       initial_source_event->tenant_id!=stream_.tenant_id ||
       initial_source_event->partition_key!=stream_.partition_key ||
       initial_source_event->producer_id!=stream_.producer_id ||
       initial_source_event->producer_sequence!=1))
    return;
  const bool live_candidates=storage_.requires_live_candidate();
  for (const auto& command:commands) {
    if (!valid_command(command,stream_) ||
        command.live_candidate.has_value()!=live_candidates ||
        (command.live_candidate && !storage_.matches_live_candidate(
            *command.live_candidate,command.candidate_index,command.command.intent)) ||
        (initial_source_event &&
         command.fill_event_id==initial_source_event->event_id))
      return;
    for (std::size_t i=0;i<command_count_;++i) {
      const auto& other=commands_[i];
      if (command.event.event_id==other.event.event_id ||
          command.event.producer_sequence==other.event.producer_sequence ||
          command.plan_id==other.plan_id ||
          command.fill_event_id==other.fill_event_id ||
          command.execution_id==other.execution_id)
        return;
    }
    commands_[command_count_++]=command;
  }
  for (const auto& item:corrections) {
    const auto& key=item.correction.source_key;
    if (!item.event.valid() || !item.risk_token ||
        item.event.tenant_id!=stream_.tenant_id ||
        item.event.partition_key!=stream_.partition_key ||
        key.tenant_id!=stream_.tenant_id || key.producer_id!=stream_.producer_id ||
        key.partition_key!=stream_.partition_key || key.epoch!=stream_.epoch ||
        !execution::ExecutionCorrectionLedgerV2::valid_event(item.correction))
      return;
    const auto conflicts=[&](const auto& other) {
      return other.event.event_id==item.event.event_id ||
          other.event.producer_sequence==item.event.producer_sequence;
    };
    for (std::size_t i=0;i<command_count_;++i)
      if (conflicts(commands_[i]) || commands_[i].fill_event_id==key.event_id) return;
    for (std::size_t i=0;i<correction_count_;++i)
      if (conflicts(corrections_[i]) ||
          corrections_[i].correction.source_key.tie()==key.tie()) return;
    corrections_[correction_count_++]=item;
  }
  valid_=true;
}

const CausalSimulationCommandV1* OwnerCausalExecutionLoopV1::find(
    const runtime::EventEnvelopeV1& event) const noexcept {
  for (std::size_t i=0;i<command_count_;++i) {
    if (same_envelope(commands_[i].event,event)) return &commands_[i];
  }
  return nullptr;
}

const CausalSimulationCorrectionV1* OwnerCausalExecutionLoopV1::find_correction(
    const runtime::EventEnvelopeV1& event) const noexcept {
  for (std::size_t i=0;i<correction_count_;++i)
    if (same_envelope(corrections_[i].event,event)) return &corrections_[i];
  return nullptr;
}

const OwnerCausalExecutionLoopV1::RecoveredTradeV1*
OwnerCausalExecutionLoopV1::find_recovered_trade(
    const runtime::EventEnvelopeV1& event) const noexcept {
  for (std::size_t i=0;i<recovered_trade_count_;++i) {
    if (same_envelope(recovered_trades_[i].owner_event,event))
      return &recovered_trades_[i];
  }
  return nullptr;
}

bool OwnerCausalExecutionLoopV1::bind_owner() noexcept {
  if (!valid_ || !storage_.owner_ready() || storage_.stopping() ||
      !gateway_.response_owner_ready() || gateway_.stopping())
    return false;
  const bool ready=initial_source_event_
      ? gate_.ready_for(storage_,projection_) && !projection_.applied_cut()
      : gate_.ready_from_applied_source(storage_,projection_);
  return ready && trade_bus_.bind_producer()==runtime::QueueStatusV1::Ok &&
      trade_bus_.bind_consumer(0)==runtime::QueueStatusV1::Ok &&
      loop_.bind_owner();
}

runtime::PartitionSchedulerStatusV1 OwnerCausalExecutionLoopV1::register_with(
    runtime::InMemoryPartitionSchedulerV1& scheduler) noexcept {
  const runtime::PartitionKeyV1 source{stream_.tenant_id,stream_.partition_key};
  if (!valid_ || loop_.partition_key()!=source)
    return runtime::PartitionSchedulerStatusV1::InvalidLoop;
  return scheduler.register_loop(loop_);
}

runtime::TradingApplicationStatusV1 OwnerCausalExecutionLoopV1::register_with(
    runtime::TradingApplicationHostV1& host,
    CausalExecutionHostCallbacksV1 callbacks) noexcept {
  using Status=runtime::TradingApplicationStatusV1;
  const runtime::PartitionKeyV1 source{stream_.tenant_id,stream_.partition_key};
  if (!valid_ || loop_.partition_key()!=source || hosted_.prepare_workers ||
      !callbacks.prepare_workers || !callbacks.producer_quiesced ||
      !callbacks.report_stop ||
      (initial_source_event_ &&
       callbacks.source_bootstrap_timeout<=std::chrono::milliseconds::zero()))
    return Status::InvalidPartition;
  const auto status=host.add(loop_,{this,
      [](void* context) noexcept {
        return static_cast<OwnerCausalExecutionLoopV1*>(context)->prepare_hosted();
      },
      [](void* context) noexcept {
        const auto& callbacks=static_cast<OwnerCausalExecutionLoopV1*>(context)->hosted_;
        return callbacks.producer_quiesced(callbacks.context);
      },
      [](void* context,runtime::TradingApplicationExitV1 exit) noexcept {
        auto& self=*static_cast<OwnerCausalExecutionLoopV1*>(context);
        const auto unresolved=self.unresolved_current();
        self.storage_.stop();
        self.gateway_.stop();
        const auto& callbacks=self.hosted_;
        callbacks.report_stop(callbacks.context,exit,unresolved);
      }});
  if (status==Status::Ok) hosted_=callbacks;
  return status;
}

bool OwnerCausalExecutionLoopV1::prepare_hosted() noexcept {
  if (!hosted_.prepare_workers(hosted_.context) || !bind_owner()) return false;
  // A fresh partition can only move its initial non-economic source record
  // to the applied cut during preparation. Drive its completion transitions
  // directly so even an accidentally queued command cannot run before Ready.
  using Clock=std::chrono::steady_clock;
  const auto started=Clock::now();
  while (phase_!=Phase::Idle) {
    if (std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-started)
        >=hosted_.source_bootstrap_timeout) return false;
    const auto progress=[this] {
      runtime::HotPathIoScopeV1 scope;
      switch (phase_) {
        case Phase::SubmitSource:
        case Phase::ApplySource:
          return advance();
        case Phase::WaitSource:
          return collect_storage();
        default:
          return Poll::Fatal;
      }
    }();
    if (progress==Poll::Fatal) return false;
    if (phase_!=Phase::Idle) std::this_thread::sleep_for(std::chrono::microseconds(50));
  }
  return true;
}

runtime::PartitionSubmitStatusV1 OwnerCausalExecutionLoopV1::try_submit(
    const runtime::EventEnvelopeV1& event) noexcept {
  using Status=runtime::PartitionSubmitStatusV1;
  if (!valid_) return Status::InvalidConfig;
  return find(event) || find_correction(event) || find_recovered_trade(event)
      ? executor_.try_submit(event) : Status::InvalidEnvelope;
}

bool OwnerCausalExecutionLoopV1::accept_recovered_trade(
    const runtime::EventEnvelopeV1& owner_event,
    const execution::TradeReportV1& report,
    const Grc2RoutePermitV1& permit) noexcept {
  if (!valid_ || loop_.state()!=runtime::EventLoopStateV1::NotStarted ||
      recovered_trade_count_>=recovered_trades_.size() || !owner_event.valid() ||
      !report.envelope.valid() || owner_event.tenant_id!=stream_.tenant_id ||
      owner_event.partition_key!=stream_.partition_key ||
      !command_count_ || owner_event.producer_id!=commands_[0].event.producer_id ||
      owner_event.correlation_id!=report.envelope.correlation_id ||
      report.envelope.tenant_id!=stream_.tenant_id ||
      report.envelope.partition_key!=stream_.partition_key ||
      report.envelope.producer_id!=stream_.producer_id ||
      report.envelope.correlation_id==0 || !report.execution_id || !report.order_id ||
      !report.order_revision || !report.account_id || !report.venue_session_id ||
      !report.venue_id || !report.instrument_id || !report.quantity_lots ||
      report.price_ticks<=0) return false;
  const auto& record=permit.ack().record;
  const auto& command=record.command;
  const auto& intent=command.intent;
  bool permit_belongs_to_owner=false;
  std::uint64_t expected_venue_session_id{};
  for (std::size_t i=0;i<command_count_;++i) {
    if (commands_[i].plan_id==report.envelope.correlation_id &&
        same_risk_command(commands_[i].command,command) &&
        commands_[i].venue_session_id==report.venue_session_id) {
      permit_belongs_to_owner=true;
      expected_venue_session_id=commands_[i].venue_session_id;
      break;
    }
  }
  if (!permit.admission().token || record.prepared_status!=
          trading_sim::RiskOmsStatusV1::Ready ||
      !permit_belongs_to_owner ||
      permit.admission().command_id!=command.risk_command_id ||
      !same_intent(permit.admission().intent,intent) ||
      permit.hold().order!=command.order_id ||
      permit.hold().revision!=command.order_revision ||
      command.reservation_id==0 || report.envelope.tenant_id!=intent.tenant_id ||
      report.account_id!=intent.account_id || report.order_id!=command.order_id ||
      report.order_revision!=command.order_revision || report.venue_id!=intent.venue_id ||
      report.instrument_id!=intent.instrument_id || report.side!=intent.side ||
      report.quantity_lots>intent.open_quantity_lots ||
      (intent.side==contracts::Side::Buy &&
       report.price_ticks>intent.limit_price_ticks) ||
      (intent.side==contracts::Side::Sell &&
       report.price_ticks<intent.limit_price_ticks)) return false;
  const auto cut=projection_.applied_cut();
  if (!cut ||
      std::tie(cut->source.stream.tenant_id,cut->source.stream.producer_id,
               cut->source.stream.partition_key,cut->source.stream.epoch)!=
          std::tie(stream_.tenant_id,stream_.producer_id,
                   stream_.partition_key,stream_.epoch) ||
      cut->source.prefix.sequence==std::numeric_limits<std::uint64_t>::max() ||
      report.envelope.producer_sequence!=cut->source.prefix.sequence+1)
    return false;
  for (std::size_t i=0;i<recovered_trade_count_;++i)
    if (recovered_trades_[i].owner_event.event_id==owner_event.event_id ||
        recovered_trades_[i].owner_event.producer_sequence==owner_event.producer_sequence ||
        recovered_trades_[i].report.envelope.event_id==report.envelope.event_id ||
        recovered_trades_[i].report.execution_id==report.execution_id ||
        recovered_trades_[i].report.envelope.producer_sequence==
            report.envelope.producer_sequence) return false;
  for (std::size_t i=0;i<command_count_;++i)
    if (commands_[i].event.event_id==owner_event.event_id ||
        commands_[i].event.producer_sequence==owner_event.producer_sequence)
      return false;
  for (std::size_t i=0;i<correction_count_;++i)
    if (corrections_[i].event.event_id==owner_event.event_id ||
        corrections_[i].event.producer_sequence==owner_event.producer_sequence)
      return false;
  auto& staged=recovered_trades_[recovered_trade_count_++];
  staged.owner_event=owner_event;
  staged.report=report;
  staged.expected_venue_session_id=expected_venue_session_id;
  staged.permit=permit;
  return true;
}

runtime::PartitionPrepareStatusV2 OwnerCausalExecutionLoopV1::prepare(
    void* context,const runtime::EventEnvelopeV1& event) noexcept {
  using Status=runtime::PartitionPrepareStatusV2;
  auto& self=*static_cast<OwnerCausalExecutionLoopV1*>(context);
  if (self.phase_!=Phase::Idle) return Status::RetryLater;
  self.active_=self.find(event);
  self.active_correction_=self.find_correction(event);
  self.active_recovered_trade_=self.find_recovered_trade(event);
  const auto kinds=static_cast<unsigned>(self.active_!=nullptr)+
      static_cast<unsigned>(self.active_correction_!=nullptr)+
      static_cast<unsigned>(self.active_recovered_trade_!=nullptr);
  return kinds==1 ? Status::Ready : Status::Fatal;
}

void OwnerCausalExecutionLoopV1::commit(
    void* context,const runtime::EventEnvelopeV1& event) noexcept {
  auto& self=*static_cast<OwnerCausalExecutionLoopV1*>(context);
  self.current_={};
  self.current_.event_id=event.event_id;
  if (self.active_recovered_trade_) {
    self.current_.fill=self.active_recovered_trade_->report;
    self.phase_=Phase::PublishTrade;
  } else {
    self.phase_=self.active_correction_ ? Phase::SubmitCorrection : Phase::SubmitRisk;
  }
}

Poll OwnerCausalExecutionLoopV1::advance(void* context) noexcept {
  return static_cast<OwnerCausalExecutionLoopV1*>(context)->advance();
}

Poll OwnerCausalExecutionLoopV1::collect_storage(void* context) noexcept {
  return static_cast<OwnerCausalExecutionLoopV1*>(context)->collect_storage();
}

bool OwnerCausalExecutionLoopV1::drained(void* context) noexcept {
  return static_cast<const OwnerCausalExecutionLoopV1*>(context)->phase_==
      Phase::Idle;
}

Poll OwnerCausalExecutionLoopV1::submitted(Submit status,Phase next) noexcept {
  if (status==Submit::Backpressure) return Poll::RetryLater;
  if (status!=Submit::Accepted) return Poll::Fatal;
  phase_=next;
  return Poll::Consumed;
}

Poll OwnerCausalExecutionLoopV1::advance() noexcept {
  switch (phase_) {
    case Phase::SubmitSource:
      return submitted(storage_.try_submit_non_economic(*initial_source_event_,
          projection_.authority_generation()),Phase::WaitSource);
    case Phase::SubmitCorrection: {
      const auto result=gate_.submit_correction(
          active_correction_->correction,active_correction_->risk_token);
      if (result!=Submit::Invalid) return submitted(result,Phase::WaitCorrection);
      current_.projection=ApplyIngressResultV1{
          ApplyIngressStatusV1::Unavailable,{},{}};
      finish();
      return Poll::Consumed;
    }
    case Phase::ApplySource:
    case Phase::ApplyTrade: {
      const bool trade=phase_==Phase::ApplyTrade;
      const auto fill_event_id=!trade ? 0 : active_recovered_trade_
          ? active_recovered_trade_->report.envelope.event_id
          : active_ ? active_->fill_event_id : 0;
      const auto applied=trade && storage_.requires_fill_handoff() ?
          storage_.apply_polled_fill(projection_,fill_event_id) :
          projection_.apply(*resolved_,resolved_authority_generation_);
      if (applied.status==ApplyIngressStatusV1::RetryLater) return Poll::RetryLater;
      const auto expected=trade ? ApplyIngressStatusV1::Applied :
                                 ApplyIngressStatusV1::ClassifiedNoEconomic;
      if (applied.status!=expected || !applied.cut) return Poll::Fatal;
      resolved_.reset();
      if (trade) {
        current_.projection=applied;
        finish();
      } else {
        phase_=Phase::Idle;
      }
      return Poll::Consumed;
    }
    case Phase::SubmitRisk: {
      using Status=Grc2GateSubmitStatusV1;
      const auto result=gate_.submit(active_->command,projection_.applied_cut());
      if (result.status==Status::Backpressure) return Poll::RetryLater;
      if (result.status==Status::Replay && result.business) {
        current_.business=*result.business;
        current_.replayed=true;
        current_.replay_reservation=result.replay_reservation;
        finish();
      } else if (result.status==Status::TransportAccepted) {
        phase_=Phase::WaitRisk;
      } else {
        return Poll::Fatal;
      }
      return Poll::Consumed;
    }
    case Phase::SubmitReady: {
      const auto& command=*active_;
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
      const auto& hooks=storage_.config_.hooks;
      if (hooks.route_timing)
        hooks.route_timing(hooks.route_timing_context,
            PartitionStorageRequestKindV1::RouteReady,command.plan_id,
            PartitionRouteTimingStageV1::OwnerSubmitStarted);
#endif
      const auto status=command.live_candidate
          ? storage_.try_submit_route_ready(command.plan_id,*permit_,
                command.candidate_index,command.venue_session_id,
                *command.live_candidate)
          : storage_.try_submit_route_ready(command.plan_id,*permit_,
                command.candidate_index,command.venue_session_id);
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
      if (hooks.route_timing)
        hooks.route_timing(hooks.route_timing_context,
            PartitionStorageRequestKindV1::RouteReady,command.plan_id,
            PartitionRouteTimingStageV1::OwnerSubmitFinished);
#endif
      return submitted(status,Phase::WaitReady);
    }
    case Phase::SubmitClaim:
      if (gateway_.stopping()) return Poll::Fatal;
      {
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
        const auto& hooks=storage_.config_.hooks;
        if (hooks.route_timing)
          hooks.route_timing(hooks.route_timing_context,
              PartitionStorageRequestKindV1::RouteClaim,active_->plan_id,
              PartitionRouteTimingStageV1::OwnerSubmitStarted);
#endif
        const auto status=storage_.try_submit_route_claim(active_->plan_id,*permit_,
            active_->candidate_index,active_->venue_session_id);
#if defined(GTRADER_GRO2_IO_METRICS_TESTING)
        if (hooks.route_timing)
          hooks.route_timing(hooks.route_timing_context,
              PartitionStorageRequestKindV1::RouteClaim,active_->plan_id,
              PartitionRouteTimingStageV1::OwnerSubmitFinished);
#endif
        return submitted(status,Phase::WaitClaim);
      }
    case Phase::WaitGateway:
      return take_gateway();
    case Phase::PublishTrade: {
      std::array<std::uint8_t,execution::kTradeReportMessagePayloadSizeV1> payload{};
      const auto message=execution::encode_trade_report_message_v1(
          *current_.fill,stream_.epoch,payload);
      if (!message) return Poll::Fatal;
      const auto status=trade_bus_.try_publish(*message);
      if (status==runtime::MessageBusPublishStatusV1::Backpressure)
        return Poll::RetryLater;
      if (status!=runtime::MessageBusPublishStatusV1::Published) return Poll::Fatal;
      phase_=Phase::SubmitTrade;
      return Poll::Consumed;
    }
    case Phase::SubmitTrade: {
      const auto next=trade_bus_.front(0);
      if (next.status!=runtime::QueueStatusV1::Ok) return Poll::Fatal;
      const bool requires_preflight=storage_.requires_fill_handoff();
      if (requires_preflight) {
        const auto& report=*current_.fill;
        const auto& trade_permit=active_recovered_trade_
            ? *active_recovered_trade_->permit : *permit_;
        const auto& record=trade_permit.ack().record;
        const auto plan_id=active_recovered_trade_
            ? report.envelope.correlation_id : active_->plan_id;
        const auto session_id=active_recovered_trade_
            ? active_recovered_trade_->expected_venue_session_id
            : active_->venue_session_id;
        const auto reservation_id=active_recovered_trade_
            ? record.command.reservation_id : active_->command.reservation_id;
        const trading_sim::BoundTradeV1 candidate{
            report,plan_id,session_id,trade_permit.admission().token,reservation_id,
            {stream_.tenant_id,stream_.producer_id,stream_.partition_key,
             stream_.epoch,report.envelope.event_id}};
        using Trade=trading_sim::TradeApplyStatusV1;
        const auto status=projection_.preflight_trade(candidate);
        if (status==Trade::Grc1Pending || status==Trade::ClaimInFlight)
          return Poll::RetryLater;
        if (status!=Trade::Ready) return Poll::Fatal;
      }
      const auto result=submitted(storage_.submit_trade_message(
          next.message,projection_.authority_generation(),requires_preflight),Phase::WaitTrade);
      if (result==Poll::Consumed &&
          trade_bus_.discard_front(0)!=runtime::QueueStatusV1::Ok)
        return Poll::Fatal;
      return result;
    }
    default:
      return Poll::Empty;
  }
}

Poll OwnerCausalExecutionLoopV1::collect_storage() noexcept {
  // A retained ingress credential is earlier than every completion still in
  // the storage queue. Keep it owner-local until its Risk projection commits.
  if (phase_==Phase::ApplySource || phase_==Phase::ApplyTrade)
    return Poll::Empty;
  const auto completion=storage_.try_poll();
  if (!completion) {
    if (!storage_.owner_ready() || storage_.stopping()) return Poll::Fatal;
    return Poll::Empty;
  }
  const auto& done=*completion;
  if (done.revocation) {
    if (!projection_.revoke_authority(*done.revocation)) return Poll::Fatal;
    return Poll::Fatal;
  }
  switch (phase_) {
    case Phase::WaitCorrection: {
      if (done.kind!=Kind::CorrectionIngress ||
          done.request_id!=active_correction_->correction.source_key.event_id)
        return Poll::Fatal;
      const auto applied=gate_.on_correction_completion(done.request_id);
      if (gate_.faulted() || (applied.status!=ApplyIngressStatusV1::Applied &&
          applied.status!=ApplyIngressStatusV1::Replay &&
          done.status!=Done::IngressRejected))
        return Poll::Fatal;
      current_.projection=applied;
      current_.replayed=applied.status==ApplyIngressStatusV1::Replay;
      finish();
      break;
    }
    case Phase::WaitSource:
    case Phase::WaitTrade: {
      const bool trade=phase_==Phase::WaitTrade;
      const auto event_id=!trade ? initial_source_event_->event_id :
          active_recovered_trade_
              ? active_recovered_trade_->report.envelope.event_id
              : active_ ? active_->fill_event_id : 0;
      if (!event_id) return Poll::Fatal;
      if ((!done.resolved && !(trade && storage_.requires_fill_handoff())) ||
          done.request_id!=event_id ||
          done.kind!=(trade ? Kind::EconomicIngress : Kind::NonEconomicIngress) ||
          done.status!=(trade ? Done::IngressApplied : Done::IngressNoEconomic))
        return Poll::Fatal;
      resolved_=done.resolved;
      resolved_authority_generation_=done.authority_generation;
      phase_=trade ? Phase::ApplyTrade : Phase::ApplySource;
      break;
    }
    case Phase::WaitRisk: {
      const auto result=gate_.on_completion(done);
      if (result.status!=Grc2GateCompletionStatusV1::BusinessApplied ||
          !result.business)
        return Poll::Fatal;
      current_.business=*result.business;
      if (result.route_permit) {
        permit_=*result.route_permit;
        phase_=Phase::SubmitReady;
      } else {
        if (result.business->status==trading_sim::RiskOmsStatusV1::Applied)
          return Poll::Fatal;
        finish();
      }
      break;
    }
    case Phase::WaitReady:
      if (done.kind!=Kind::RouteReady || done.request_id!=active_->plan_id ||
          done.status!=Done::RouteReady) return Poll::Fatal;
      phase_=Phase::SubmitClaim;
      break;
    case Phase::WaitClaim:
      if (done.kind!=Kind::RouteClaim || done.request_id!=active_->plan_id)
        return Poll::Fatal;
      if (done.status==Done::RouteBackpressure) {
        phase_=Phase::SubmitClaim;
      } else if (done.status==Done::RouteClaimed) {
        phase_=Phase::WaitGateway;
      } else {
        return Poll::Fatal;
      }
      break;
    default:
      return Poll::Fatal;
  }
  return Poll::Consumed;
}

Poll OwnerCausalExecutionLoopV1::take_gateway() noexcept {
  if (gateway_.stopping() || !gateway_.response_owner_ready()) return Poll::Fatal;
  const auto response=gateway_.try_poll();
  if (!response) return Poll::Empty;
  const auto& command=active_->command;
  const auto& intent=command.intent;
  const ems::RoutePlanV1 expected{
      active_->plan_id,intent.intent_id,intent.tenant_id,intent.account_id,
      command.order_id,command.order_revision,command.reservation_id,
      intent.venue_id,intent.instrument_id,intent.open_quantity_lots,
      permit_->admission().token,intent.side,intent.limit_price_ticks,
      active_->venue_session_id};
  const auto cut=projection_.applied_cut();
  if (response->status!=gateway_sim::AsyncGatewayResponseStatusV1::HandoffObserved ||
      response->plan!=expected || !cut ||
      cut->source.prefix.sequence==std::numeric_limits<std::uint64_t>::max())
    return Poll::Fatal;
  current_.fill=gateway_sim::SimulatedGatewayV1::fill(response->plan,stream_,
      cut->source.prefix.sequence+1,active_->fill_event_id,active_->execution_id,
      active_->venue_session_id,active_->fill_lots,active_->fill_price_ticks);
  if (!current_.fill) return Poll::Fatal;
  phase_=Phase::PublishTrade;
  return Poll::Consumed;
}

std::optional<CausalSimulationUnresolvedV1>
OwnerCausalExecutionLoopV1::unresolved_current() const noexcept {
  if (loop_.state()!=runtime::EventLoopStateV1::Faulted) return std::nullopt;
  if (active_) return CausalSimulationUnresolvedV1{active_->event,phase_};
  if (active_correction_)
    return CausalSimulationUnresolvedV1{active_correction_->event,phase_};
  if (active_recovered_trade_)
    return CausalSimulationUnresolvedV1{
        active_recovered_trade_->report.envelope,phase_};
  if (phase_==Phase::SubmitSource || phase_==Phase::WaitSource ||
      phase_==Phase::ApplySource)
    return CausalSimulationUnresolvedV1{*initial_source_event_,phase_};
  return std::nullopt;
}

void OwnerCausalExecutionLoopV1::finish() noexcept {
  last_completion_=current_;
  ++completed_commands_;
  active_=nullptr;
  active_correction_=nullptr;
  active_recovered_trade_=nullptr;
  permit_.reset();
  phase_=Phase::Idle;
}

} // namespace gtrader::execution_projection

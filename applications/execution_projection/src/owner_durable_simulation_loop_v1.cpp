#include <gtrader/execution_projection/owner_durable_simulation_loop_v1.hpp>

namespace gtrader::execution_projection {
namespace {
bool same_event(const runtime::EventEnvelopeV1& a,
                const runtime::EventEnvelopeV1& b) noexcept {
  return a.event_id==b.event_id && a.tenant_id==b.tenant_id &&
      a.partition_key==b.partition_key && a.producer_id==b.producer_id &&
      a.producer_sequence==b.producer_sequence &&
      a.correlation_id==b.correlation_id && a.causation_id==b.causation_id &&
      a.schema_version==b.schema_version;
}
}

OwnerDurableSimulationLoopV1::OwnerDurableSimulationLoopV1(
    runtime::InMemoryPartitionExecutorV1& executor,
    trading_sim::CommitGateV1& gate,ems::AsyncGrc1OutboxWorkerV1& outbox,
    gateway_sim::AsyncSimulatedGatewayV1& gateway,OwnedIngressBridgeV1& bridge,
    AppliedIngressProjectionV1& projection,
    runtime::BoundedSpscQueueV1<execution::TradeReportV1>& reports,
    std::span<const SimulationCommandDescriptorV1> descriptors) noexcept
    :executor_(executor),gate_(gate),outbox_(&outbox),gateway_(gateway),
     bridge_(bridge),projection_(projection),reports_(reports),
     descriptors_(descriptors),
     ports_{{{this,&poll_gate},{this,&poll_route},{this,&poll_outbox},
             {this,&poll_gateway},{this,&poll_projection}}},
     loop_(executor,{this,&prepare,&commit},ports_) {}

const SimulationCommandDescriptorV1* OwnerDurableSimulationLoopV1::find(
    const runtime::EventEnvelopeV1& event) const noexcept {
  for (const auto& descriptor:descriptors_)
    if (same_event(descriptor.event,event)) return &descriptor;
  return nullptr;
}

bool OwnerDurableSimulationLoopV1::bind_owner() noexcept {
  return !descriptors_.empty() && loop_.bind_owner();
}

runtime::PartitionSubmitStatusV1 OwnerDurableSimulationLoopV1::try_submit(
    const runtime::EventEnvelopeV1& event) noexcept {
  if (!outbox_) return runtime::PartitionSubmitStatusV1::InvalidConfig;
  if (!find(event)) return runtime::PartitionSubmitStatusV1::InvalidEnvelope;
  return executor_.try_submit(event);
}

bool OwnerDurableSimulationLoopV1::retire_route_ports() noexcept {
  if (!last_fill_ || !last_outbox_ || route_cut_ || !outbox_)
    return false;
  outbox_=nullptr;
  return true;
}

runtime::EventLoopTickResultV1 OwnerDurableSimulationLoopV1::tick() noexcept {
  if (faulted_) return {runtime::EventLoopTickStatusV1::Faulted,
                       runtime::PartitionDrainStatusV1::Empty,0};
  const auto result=loop_.tick();
  if (result.status==runtime::EventLoopTickStatusV1::Faulted) faulted_=true;
  return result;
}

runtime::PartitionPrepareStatusV2 OwnerDurableSimulationLoopV1::prepare(
    void* context,const runtime::EventEnvelopeV1& event) noexcept {
  auto& self=*static_cast<OwnerDurableSimulationLoopV1*>(context);
  const auto* descriptor=self.find(event);
  if (!descriptor || self.active_ || self.route_cut_ || self.route_submitted_)
    return runtime::PartitionPrepareStatusV2::RetryLater;
  const auto status=self.gate_.prepare_submission(descriptor->command);
  if (status==trading_sim::CommitGatePrepareStatusV1::Ready) {
    self.active_=descriptor;
    return runtime::PartitionPrepareStatusV2::Ready;
  }
  if (status==trading_sim::CommitGatePrepareStatusV1::RetryLater)
    return runtime::PartitionPrepareStatusV2::RetryLater;
  return runtime::PartitionPrepareStatusV2::Fatal;
}

void OwnerDurableSimulationLoopV1::commit(
    void* context,const runtime::EventEnvelopeV1&) noexcept {
  static_cast<OwnerDurableSimulationLoopV1*>(context)->gate_.publish_prepared();
}

runtime::CompletionPollStatusV1 OwnerDurableSimulationLoopV1::poll_gate(
    void* context) noexcept {
  auto& self=*static_cast<OwnerDurableSimulationLoopV1*>(context);
  if (!self.active_ || self.route_cut_ || self.route_submitted_)
    return runtime::CompletionPollStatusV1::Empty;
  const auto result=self.gate_.poll();
  if (result.status==trading_sim::CommitGatePollStatusV1::Pending)
    return runtime::CompletionPollStatusV1::RetryLater;
  if (result.status!=trading_sim::CommitGatePollStatusV1::BusinessApplied ||
      !result.cut) return runtime::CompletionPollStatusV1::Fatal;
  self.route_cut_=*result.cut;
  self.last_cut_=*result.cut;
  return runtime::CompletionPollStatusV1::Consumed;
}

runtime::CompletionPollStatusV1 OwnerDurableSimulationLoopV1::poll_route(
    void* context) noexcept {
  auto& self=*static_cast<OwnerDurableSimulationLoopV1*>(context);
  if (!self.route_cut_) return runtime::CompletionPollStatusV1::Empty;
  if (!self.outbox_) return runtime::CompletionPollStatusV1::Fatal;
  const auto status=self.outbox_->submit_fresh(self.active_->plan_id,
      *self.route_cut_,self.active_->evidence_index,
      self.active_->venue_session_id);
  if (status==ems::AsyncOutboxSubmitStatusV1::Backpressure)
    return runtime::CompletionPollStatusV1::RetryLater;
  if (status!=ems::AsyncOutboxSubmitStatusV1::Accepted)
    return runtime::CompletionPollStatusV1::Fatal;
  self.route_cut_.reset();
  self.route_submitted_=true;
  return runtime::CompletionPollStatusV1::Consumed;
}

runtime::CompletionPollStatusV1 OwnerDurableSimulationLoopV1::poll_outbox(
    void* context) noexcept {
  auto& self=*static_cast<OwnerDurableSimulationLoopV1*>(context);
  if (!self.route_submitted_ || self.last_outbox_)
    return runtime::CompletionPollStatusV1::Empty;
  if (!self.outbox_) return runtime::CompletionPollStatusV1::Fatal;
  auto completion=self.outbox_->try_poll();
  if (!completion) return runtime::CompletionPollStatusV1::Empty;
  self.last_outbox_=*completion;
  if (completion->plan_id!=self.active_->plan_id ||
      completion->ready!=ems::Gro2ReadyStatusV1::Appended ||
      completion->claim!=ems::Gro2ClaimStatusV1::Claimed)
    return runtime::CompletionPollStatusV1::Fatal;
  return runtime::CompletionPollStatusV1::Consumed;
}

runtime::CompletionPollStatusV1 OwnerDurableSimulationLoopV1::poll_gateway(
    void* context) noexcept {
  auto& self=*static_cast<OwnerDurableSimulationLoopV1*>(context);
  if (!self.last_outbox_ || self.last_fill_)
    return runtime::CompletionPollStatusV1::Empty;
  const auto reserve=self.reports_.try_reserve();
  if (reserve==runtime::QueueStatusV1::Full)
    return runtime::CompletionPollStatusV1::RetryLater;
  if (reserve!=runtime::QueueStatusV1::Ok)
    return runtime::CompletionPollStatusV1::Fatal;
  auto response=self.gateway_.try_poll();
  if (!response) {
    (void)self.reports_.abort_reserved();
    return runtime::CompletionPollStatusV1::Empty;
  }
  if (response->plan.plan_id!=self.active_->plan_id ||
      response->plan.expected_venue_session_id!=self.active_->venue_session_id ||
      response->plan.order_id!=self.active_->command.order_id ||
      response->plan.order_revision!=self.active_->command.order_revision ||
      response->plan.reservation_id!=self.active_->command.reservation_id) {
    (void)self.reports_.abort_reserved();
    return runtime::CompletionPollStatusV1::Fatal;
  }
  const auto fill=gateway_sim::SimulatedGatewayV1::fill(response->plan,
      self.active_->stream,self.active_->fill_sequence,
      self.active_->fill_event_id,self.active_->execution_id,
      self.active_->venue_session_id,self.active_->fill_lots,
      self.active_->fill_price_ticks);
  if (!fill) {
    (void)self.reports_.abort_reserved();
    return runtime::CompletionPollStatusV1::Fatal;
  }
  if (self.reports_.emplace_reserved(*fill)!=runtime::QueueStatusV1::Ok ||
      self.reports_.publish_reserved()!=runtime::QueueStatusV1::Ok)
    return runtime::CompletionPollStatusV1::Fatal;
  self.last_fill_=*fill;
  return runtime::CompletionPollStatusV1::Consumed;
}

runtime::CompletionPollStatusV1 OwnerDurableSimulationLoopV1::poll_projection(
    void* context) noexcept {
  auto& self=*static_cast<OwnerDurableSimulationLoopV1*>(context);
  if (!self.retained_projection_) {
    auto taken=self.bridge_.try_take();
    if (taken.status==BridgeTakeStatusV1::Empty)
      return runtime::CompletionPollStatusV1::Empty;
    if (taken.status!=BridgeTakeStatusV1::Taken || !taken.event)
      return runtime::CompletionPollStatusV1::Fatal;
    self.retained_projection_=*taken.event;
  }
  const auto applied=self.projection_.apply(*self.retained_projection_);
  if (applied.status==ApplyIngressStatusV1::RetryLater)
    return runtime::CompletionPollStatusV1::RetryLater;
  self.last_projection_=applied;
  self.retained_projection_.reset();
  return applied.status==ApplyIngressStatusV1::Applied ?
      runtime::CompletionPollStatusV1::Consumed :
      runtime::CompletionPollStatusV1::Fatal;
}
}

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
    std::span<const SimulationCommandDescriptorV1> descriptors,
    OwnerDurableLoopHooksV1 hooks) noexcept
    :executor_(executor),gate_(gate),outbox_(&outbox),gateway_(gateway),
     bridge_(bridge),projection_(projection),reports_(reports),
     descriptor_count_(descriptors.size()),
     descriptors_valid_(!descriptors.empty() &&
                        descriptors.size()<=kMaxDescriptors),
     ports_{{{this,&poll_gate,&route_drained},
             {this,&poll_route,&route_drained},
             {this,&poll_outbox,&route_drained},
             {this,&poll_gateway,&route_drained},
             {this,&poll_projection,&projection_drained}}},
     loop_(executor,{this,&prepare,&commit},ports_),hooks_(hooks) {
  if (bridge_.bind_authority(projection_)!=BridgeBindStatusV1::Bound) {
    descriptors_valid_=false;
    return;
  }
  if (!descriptors_valid_) return;
  for (std::size_t i=0;i<descriptor_count_;++i) {
    if (!descriptors[i].event.valid() || !descriptors[i].plan_id ||
        !descriptors[i].venue_session_id || !descriptors[i].fill_sequence ||
        !descriptors[i].fill_event_id || !descriptors[i].execution_id ||
        !descriptors[i].fill_lots) {
      descriptors_valid_=false;
      return;
    }
    for (std::size_t j=0;j<i;++j)
      if (same_event(descriptors[i].event,descriptors[j].event) ||
          descriptors[i].plan_id==descriptors[j].plan_id) {
        descriptors_valid_=false;
        return;
      }
    descriptors_[i]=descriptors[i];
  }
}

const SimulationCommandDescriptorV1* OwnerDurableSimulationLoopV1::find(
    const runtime::EventEnvelopeV1& event) const noexcept {
  if (!descriptors_valid_) return nullptr;
  for (std::size_t i=0;i<descriptor_count_;++i)
    if (same_event(descriptors_[i].event,event)) return &descriptors_[i];
  return nullptr;
}

bool OwnerDurableSimulationLoopV1::bind_owner() noexcept {
  if (!descriptors_valid_ || !gateway_.response_owner_ready() ||
      !loop_.bind_owner()) return false;
  owner_=std::this_thread::get_id();
  return true;
}

runtime::PartitionSubmitStatusV1 OwnerDurableSimulationLoopV1::try_submit(
    const runtime::EventEnvelopeV1& event) noexcept {
  const auto prior=submit_state_.fetch_add(2U,std::memory_order_acq_rel);
  if (prior&1U) {
    submit_state_.fetch_sub(2U,std::memory_order_release);
    return runtime::PartitionSubmitStatusV1::InvalidConfig;
  }
  if (hooks_.entered_after_admission)
    hooks_.entered_after_admission->store(true,std::memory_order_release);
  while (hooks_.pause_after_admission &&
         hooks_.pause_after_admission->load(std::memory_order_acquire))
    std::this_thread::yield();
  if (!descriptors_valid_ || !find(event)) {
    submit_state_.fetch_sub(2U,std::memory_order_release);
    return descriptors_valid_ ?
        runtime::PartitionSubmitStatusV1::InvalidEnvelope :
        runtime::PartitionSubmitStatusV1::InvalidConfig;
  }
  const auto status=executor_.try_submit(event);
  if (status==runtime::PartitionSubmitStatusV1::Accepted)
    submitted_commands_.fetch_add(1,std::memory_order_release);
  submit_state_.fetch_sub(2U,std::memory_order_release);
  return status;
}

bool OwnerDurableSimulationLoopV1::retire_route_ports() noexcept {
  if (owner_!=std::this_thread::get_id() || !outbox_)
    return false;
  // Close producer admission even when an accepted command still needs to
  // complete. The owner can keep ticking and retry retirement later.
  submit_state_.fetch_or(1U,std::memory_order_acq_rel);
  if (!last_fill_ ||
      submit_state_.load(std::memory_order_acquire)!=1U ||
      !route_drained(this)) {
    return false;
  }
  outbox_=nullptr;
  if (report_production()==ReportProductionStateV1::Open)
    report_production_.store(ReportProductionStateV1::Finished,
                             std::memory_order_release);
  return true;
}

bool OwnerDurableSimulationLoopV1::request_stop() noexcept {
  if (owner_!=std::this_thread::get_id()) return false;
  const auto state=loop_.state();
  if (state==runtime::EventLoopStateV1::Faulted) return false;
  if (state!=runtime::EventLoopStateV1::Running || stop_requested_) return true;
  submit_state_.fetch_or(1U,std::memory_order_acq_rel);
  stop_requested_=true;
  return true;
}

bool OwnerDurableSimulationLoopV1::route_drained(void* context) noexcept {
  const auto& self=*static_cast<OwnerDurableSimulationLoopV1*>(context);
  return !self.active_ && !self.route_cut_ && !self.route_submitted_ &&
      self.completed_commands_==
          self.submitted_commands_.load(std::memory_order_acquire);
}

bool OwnerDurableSimulationLoopV1::projection_drained(void* context) noexcept {
  const auto& self=*static_cast<OwnerDurableSimulationLoopV1*>(context);
  return self.report_production()==ReportProductionStateV1::Finished &&
      !self.retained_projection_ && self.reports_.pending()==0 &&
      self.bridge_.drained();
}

runtime::EventLoopTickResultV1 OwnerDurableSimulationLoopV1::tick() noexcept {
  if (owner_!=std::this_thread::get_id()) return loop_.tick();
  if (faulted_) return {runtime::EventLoopTickStatusV1::Faulted,
                       runtime::PartitionDrainStatusV1::Empty,0};
  // Submissions admitted by this adapter can still enter the executor until
  // the adapter's outer admission gate is closed and empty.
  if (stop_requested_ && submit_state_.load(std::memory_order_acquire)==1U)
    (void)loop_.request_stop();
  const auto result=loop_.tick();
  if (result.status==runtime::EventLoopTickStatusV1::Faulted) {
    faulted_=true;
    report_production_.store(ReportProductionStateV1::Faulted,
                             std::memory_order_release);
  } else if (stop_requested_ && loop_.state()==runtime::EventLoopStateV1::Draining &&
             route_drained(this)) {
    report_production_.store(ReportProductionStateV1::Finished,
                             std::memory_order_release);
    stop_requested_=false;
  }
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
  auto& self=*static_cast<OwnerDurableSimulationLoopV1*>(context);
  self.last_cut_.reset();
  self.last_business_.reset();
  self.gate_.publish_prepared();
}

runtime::CompletionPollStatusV1 OwnerDurableSimulationLoopV1::poll_gate(
    void* context) noexcept {
  auto& self=*static_cast<OwnerDurableSimulationLoopV1*>(context);
  if (!self.active_ || self.route_cut_ || self.route_submitted_)
    return runtime::CompletionPollStatusV1::Empty;
  if (!self.gate_.operational())
    return runtime::CompletionPollStatusV1::Fatal;
  const auto result=self.gate_.poll();
  if (result.status==trading_sim::CommitGatePollStatusV1::Pending)
    return runtime::CompletionPollStatusV1::RetryLater;
  if (result.status!=trading_sim::CommitGatePollStatusV1::BusinessApplied)
    return runtime::CompletionPollStatusV1::Fatal;
  self.last_business_=result.business;
  if (self.completed_commands_<self.completed_event_ids_.size())
    self.completed_event_ids_[self.completed_commands_]=
        self.active_->event.event_id;
  ++self.completed_commands_;
  self.last_completed_event_id_=self.active_->event.event_id;
  if (!result.cut) {
    self.active_=nullptr;
    return runtime::CompletionPollStatusV1::Consumed;
  }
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
  self.last_outbox_.reset();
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
  if (!completion) return self.outbox_->stopping() || self.outbox_->faulted() ?
      runtime::CompletionPollStatusV1::Fatal :
      runtime::CompletionPollStatusV1::Empty;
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
  if (!self.route_submitted_ || !self.last_outbox_)
    return runtime::CompletionPollStatusV1::Empty;
  if (self.gateway_.stopping() || !self.gateway_.response_owner_ready())
    return runtime::CompletionPollStatusV1::Fatal;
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
  self.active_=nullptr;
  self.route_submitted_=false;
  return runtime::CompletionPollStatusV1::Consumed;
}

runtime::CompletionPollStatusV1 OwnerDurableSimulationLoopV1::poll_projection(
    void* context) noexcept {
  auto& self=*static_cast<OwnerDurableSimulationLoopV1*>(context);
  if (!self.retained_projection_) {
    auto taken=self.bridge_.try_take();
    if (taken.status==BridgeTakeStatusV1::Empty)
      return runtime::CompletionPollStatusV1::Empty;
    if (taken.status!=BridgeTakeStatusV1::Taken)
      return runtime::CompletionPollStatusV1::Fatal;
    if (taken.revocation)
      return self.projection_.revoke_authority(*taken.revocation) ?
          runtime::CompletionPollStatusV1::Consumed :
          runtime::CompletionPollStatusV1::Fatal;
    if (!taken.event) return runtime::CompletionPollStatusV1::Fatal;
    self.retained_projection_=*taken.event;
    self.retained_projection_authority_generation_=
        taken.authority_generation;
  }
  const auto applied=self.projection_.apply(*self.retained_projection_,
      self.retained_projection_authority_generation_);
  if (applied.status==ApplyIngressStatusV1::RetryLater)
    return runtime::CompletionPollStatusV1::RetryLater;
  self.last_projection_=applied;
  self.retained_projection_.reset();
  return applied.status==ApplyIngressStatusV1::Applied ||
         applied.status==ApplyIngressStatusV1::ClassifiedNoEconomic ?
      runtime::CompletionPollStatusV1::Consumed :
      runtime::CompletionPollStatusV1::Fatal;
}
}

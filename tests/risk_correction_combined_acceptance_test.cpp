#include <gtrader/crossing/crossing.hpp>
#include <gtrader/ems/durable_route_outbox_v1.hpp>
#include <gtrader/gateway_sim/simulated_gateway_v1.hpp>
#include <gtrader/risk/durable_risk_consumer_checkpoint_v1.hpp>
#include <gtrader/risk/external_correction_reconciler_v1.hpp>
#include <gtrader/risk/external_fill_reconciler_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include <gtrader/positions/durable_position_checkpoint_v2.hpp>
#include <gtrader/settlement/settlement_handoff_v1.hpp>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <barrier>
#include <cassert>
#include <filesystem>
#include <fcntl.h>
#include <optional>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-risk-combined-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const execution::IngressStreamV1 original_stream{1,90,7,42};
  const execution::IngressStreamV1 successor_stream{1,90,7,43};
  const contracts::ExecutionIntentV1 first{
      100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
  const runtime::EventIdentityV1 partial_event{1,90,7,700};
  const runtime::EventIdentityV1 late_event{1,90,7,703};
  const contracts::ExternalCancelConfirmedV1 cancel{
      {702,1,7,90,2,801,700,1},7,4001,8001,95,
      10,901,1,801,99,contracts::Side::Buy,2};
  execution::ExecutionCorrectionV2 reverse{
      701,1,7,90,43,2,900,700,{1,7,4001,500},0,1,
      execution::CorrectionKindV2::Reverse};
  reverse.source_key={1,90,7,43,701};
  reverse.target_source_key={1,90,7,42,700};
  const auto original_path=dir/"original.gtw";
  const auto successor_path=dir/"successor.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto risk_path=dir/"risk.grk";
  const auto oms_path=dir/"orders.omj";
  const auto outbox_path=dir/"routes.gro";
  const auto correction_path=dir/"correction.gtc";
  const auto recovery_path=dir/"correction.gtr";
  const auto checkpoint_path=dir/"risk.grcp";
  const auto position_path=dir/"position.gpc2";
  execution::CorrectionFileIdentityV2 correction_file{};
  bool internal_won=false;
  std::optional<execution::TradeReportV1> delayed;
  {
    execution::ExecutionIngressJournal original(original_path,original_stream);
    execution::ExecutionIngressJournal successor(successor_path,successor_stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(original.healthy() && successor.healthy());
    assert(registry.register_source(original));
    assert(registry.register_source(successor));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{original_stream,successor_stream}));
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    oms::DurableReservationLedger oms(oms_path);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry);
    auto sources=execution_flow::open_registered_sources(registry);
    assert(sources && sources->size()==2);
    auto& original=*(*sources)[0];
    auto& successor=*(*sources)[1];
    assert(original.path()==original_path && successor.path()==successor_path);
    assert(risk.healthy() && oms.healthy());
    assert(risk.set_limit({1,10,99},5));
    const auto buy_admission=risk.admit(1,first).admission;
    assert(buy_admission && buy_admission->token==1);
    auto routed=first;
    routed.risk_admission_token=buy_admission->token;
    contracts::ExecutionIntentV1 seller{
        104,1,20,301,7,99,contracts::Side::Sell,90,2,0};
    assert(risk.set_limit({1,20,99},2));
    const auto sell_admission=risk.admit(60,seller).admission;
    assert(sell_admission);
    seller.risk_admission_token=sell_admission->token;
    const auto crossing=crossing::propose(routed,seller,
        {1,{{1,10,20,7,99}}},{7,99,95,1,1},{601,1,99,80,1,0,0,1});
    assert(crossing.decision==crossing::Decision::Candidate &&
           crossing.proposal && crossing.proposal->quantity_lots==2);
    const auto& candidate=*crossing.proposal;
    assert(candidate.buy_intent_id==routed.intent_id &&
           candidate.sell_intent_id==seller.intent_id);
    const auto pair_lots=candidate.quantity_lots;

    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
    assert(oms.add({1,903,1,20,7,99,2,contracts::Side::Sell})==oms::Status::Ok);
    ems::DurableRouteOutboxV1 outbox(outbox_path);
    assert(outbox.healthy());
    const auto enqueue=[&] {
      return outbox.enqueue(70,routed,*buy_admission,risk,oms,*manifest,
                            registry,*sources,901,1,801);
    };
    assert(enqueue()==ems::OutboxEnqueueStatusV1::Unavailable);
    assert(!outbox.state(70) && original.ledger().snapshot().empty());
    oms::Status external{},internal{};
    std::barrier start(2);
    std::thread external_route([&] {
      start.arrive_and_wait();
      external=oms.reserve_external(91,1,901,1,801,4);
    });
    std::thread internal_route([&] {
      start.arrive_and_wait();
      internal=oms.reserve_pair(110,candidate.tenant_id,901,1,903,1,811,812,pair_lots);
    });
    external_route.join();
    internal_route.join();
    const auto raced=oms.snapshot(1,901);
    assert(raced && raced->executed==0 && original.ledger().snapshot().empty());
    internal_won=internal==oms::Status::Ok;
    if (internal_won) {
      assert(external==oms::Status::NoCapacity &&
             raced->internal==2 && raced->external==0 &&
             oms.snapshot(1,903)->internal==2 && !oms.snapshot_hold(1,801));
      assert(enqueue()==ems::OutboxEnqueueStatusV1::Unavailable && !outbox.state(70));
      assert(oms.release_pair(111,1,811,812)==oms::Status::Ok);
      assert(oms.snapshot(1,901)->available()==4);
      assert(oms.reserve_external(91,1,901,1,801,4)==oms::Status::NoCapacity);
      assert(oms.reserve_external(112,1,901,1,801,4)==oms::Status::Ok);
    } else {
      assert(external==oms::Status::Ok && internal==oms::Status::NoCapacity &&
             raced->internal==0 && raced->external==4 &&
             oms.snapshot(1,903)->internal==0 && !oms.snapshot_hold(1,811) &&
             !oms.snapshot_hold(1,812));
    }
    assert(oms.snapshot(1,901)->external==4 && oms.snapshot(1,901)->internal==0 &&
           oms.snapshot(1,903)->internal==0 && original.ledger().snapshot().empty());
    assert(enqueue()==ems::OutboxEnqueueStatusV1::Ready);
    assert(outbox.state(70)==ems::RouteHandoffStateV1::Ready);
    const auto claim=outbox.claim(70,risk,oms,*manifest,registry,*sources);
    assert(claim.status==ems::OutboxClaimStatusV1::Claimed && claim.plan);
    assert(claim.plan->reservation_id==801 &&
           risk.route_matches(buy_admission->token,901,1,801));
    const auto second_claim=outbox.claim(70,risk,oms,*manifest,registry,*sources);
    assert(second_claim.status==ems::OutboxClaimStatusV1::Unknown && !second_claim.plan);

    const auto offered=gateway_sim::SimulatedGatewayV1::fill(
        *claim.plan,original_stream,1,partial_event.event_id,500,4001,2,90);
    assert(offered && runtime::identity_of(offered->envelope)==partial_event &&
           offered->envelope.causation_id==claim.plan->plan_id);
    const auto& partial=*offered;
    const auto oms_before_fill=oms.journal_position();
    const auto risk_before_fill=risk.journal_position();
    assert(oms_before_fill && risk_before_fill);
    assert(risk::ExternalFillReconcilerV1::apply(
        risk,oms,original,1,801,92,partial)==risk::FillReconcileStatusV1::RiskRejected);
    assert(oms.journal_position()==oms_before_fill &&
           risk.journal_position()==risk_before_fill);
    assert(original.commit_durable(partial).ack==execution::AckLevel::DurableCommitted);
    assert(original.ledger().snapshot().empty());
    assert(risk::ExternalFillReconcilerV1::apply(
        risk,oms,original,1,801,92,partial)==risk::FillReconcileStatusV1::RiskRejected);
    assert(oms.journal_position()==oms_before_fill &&
           risk.journal_position()==risk_before_fill);
    assert(original.apply_committed().ack==execution::AckLevel::BusinessApplied);
    assert(original.append(partial).status==execution::IngressAppendStatus::Replay);
    assert(risk::ExternalFillReconcilerV1::apply(
        risk,oms,original,1,801,92,partial)==risk::FillReconcileStatusV1::Applied);
    assert(oms.snapshot(1,901)->executed==2 && oms.snapshot(1,901)->external==2);
    assert(oms.request_cancel_external(95,1,801)==oms::Status::Ok);
    assert(oms.snapshot_hold(1,801)->cancel_pending &&
           oms.snapshot_hold(1,801)->lots==2 && oms.snapshot(1,901)->available()==0);
    assert(oms.reserve_pair(113,1,901,1,903,1,813,814,1)==oms::Status::NoCapacity);
    delayed=gateway_sim::SimulatedGatewayV1::fill(
        *claim.plan,successor_stream,1,late_event.event_id,501,4001,1,90);
    assert(delayed && runtime::identity_of(delayed->envelope)==late_event &&
           delayed->envelope.causation_id==claim.plan->plan_id);
  }
  {
    // Reopen the durable participants while the venue cancel is still pending.
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    oms::DurableReservationLedger oms(oms_path);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting);
    auto sources=execution_flow::open_registered_sources(registry);
    assert(oms.healthy() && risk.healthy() && sources && sources->size()==2);
    auto& original=*(*sources)[0];
    auto& successor=*(*sources)[1];
    assert(original.path()==original_path && successor.path()==successor_path);
    ems::DurableRouteOutboxV1 outbox(outbox_path,
        ems::OutboxOpenModeV1::RecoverExisting);
    const auto claim=outbox.claim(70,risk,oms,*manifest,registry,*sources);
    assert(outbox.healthy() && claim.status==ems::OutboxClaimStatusV1::Unknown &&
           !claim.plan);

    const auto order=oms.snapshot(1,901);
    const auto hold=oms.snapshot_hold(1,801);
    assert(order && order->executed==2 && order->external==2 &&
           order->internal==0 && order->cancelled==0 && order->available()==0 &&
           hold && hold->cancel_pending && !hold->cancel_confirmed &&
           hold->lots==2 && hold->cancelled_lots==0 && risk.oms_consistent(oms));
    const auto partial=original.ledger().find(partial_event);
    assert(partial && original.ledger().cancel_snapshot().empty() &&
           successor.last_durable_sequence()==0);
    const auto oms_cut=oms.journal_position();
    const auto risk_cut=risk.journal_position();
    const auto source_cut=original.validated_wal_cut();
    assert(oms_cut && risk_cut && source_cut);
    // The OMS records command attempts, including retries, for audit.
    assert(oms.request_cancel_external(95,1,801)==oms::Status::Replay);
    const auto after_cancel_retry=oms.journal_position();
    assert(after_cancel_retry && (*after_cancel_retry)[2]>(*oms_cut)[2]);
    assert(oms.reserve_pair(113,1,901,1,903,1,813,814,1)==oms::Status::NoCapacity);
    const auto after_pair_retry=oms.journal_position();
    assert(after_pair_retry && (*after_pair_retry)[2]>(*after_cancel_retry)[2]);
    assert(original.append(*partial).status==execution::IngressAppendStatus::Replay);
    assert(original.validated_wal_cut()==source_cut);
    assert(risk::ExternalFillReconcilerV1::apply(
        risk,oms,original,1,801,92,*partial)==risk::FillReconcileStatusV1::Replay);
    assert(oms.journal_position()==after_pair_retry &&
           risk.journal_position()==risk_cut);
    auto stale=*partial;
    stale.envelope.event_id=705;
    stale.execution_id=502;
    stale.quantity_lots=1;
    assert(original.append(stale).status==execution::IngressAppendStatus::OutOfOrder);
    assert(original.validated_wal_cut()==source_cut);
    assert(oms.reserve_pair(114,1,901,1,903,1,813,814,1)==oms::Status::NoCapacity);
    assert(!oms.snapshot_hold(1,813) && !oms.snapshot_hold(1,814) &&
           oms.snapshot(1,903)->internal==0);
    assert(original.ledger().snapshot().size()==1 && oms.snapshot(1,901)->executed==2);
    assert(original.append_cancel_confirmed(cancel).ack==
           execution::AckLevel::BusinessApplied);
    assert(risk.register_cancel(1,96,cancel,oms,original));
    assert(oms.confirm_cancel_external_v2(96,cancel)==oms::Status::Ok);
    assert(risk.transfer_cancel(1,cancel,original)==risk::CancelStatusV1::Applied);
    assert(successor.append(*delayed).ack==execution::AckLevel::BusinessApplied);
    assert(successor.append(*delayed).status==execution::IngressAppendStatus::Replay);
    assert(risk::ExternalFillReconcilerV1::apply(
        risk,oms,successor,1,801,97,*delayed)==
        risk::FillReconcileStatusV1::Applied);
    auto second=first;
    second.intent_id=101;
    second.open_quantity_lots=3;
    assert(risk.reserved_lots({1,10,99})==1);
    assert(risk.admit(2,second).status==risk::AdmissionStatusV1::Accepted);
    assert(risk.reserved_lots({1,10,99})==4);
    positions::DurablePositionCheckpointV2 early_position(
        dir/"early-position.gpc2",81);
    assert(early_position.capture(1,*manifest,registry,oms,{},
        {&original,&successor}));
    assert(settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,early_position,{},
        {&original,&successor},{}));
    assert(successor.commit_raw_correction(reverse).ack==
           execution::AckLevel::DurableCommitted);
    assert(!settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,early_position,{},
        {&original,&successor},{}));
    {
      execution::DurableCorrectionJournalV2 created(correction_path);
      assert(created.commit(reverse)==
             execution::CorrectionStatusV2::DurableCommitted);
      assert(created.file_identity());
      correction_file=*created.file_identity();
    }
    execution::DurableCorrectionJournalV2 corrections(correction_path,
        execution::CorrectionJournalOpenModeV2::RecoverExisting,correction_file);
    const execution_flow::CorrectionBindingV2 logical{
        reverse.target,reverse.target_source_key,reverse.source_key,900,98};
    const auto binding=execution_flow::bind_correction_file(logical,corrections);
    assert(binding);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path,*binding);
    const positions::CorrectionSourceLocationV2 correction_location{
        successor_stream,correction_path,recovery_path};
    const std::vector<positions::OpenedCorrectionSourceV2> opened_correction{
        {successor_stream,&corrections,&recovery}};
    assert(!settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,early_position,{correction_location},
        {&original,&successor},opened_correction));
    auto next=first;
    next.intent_id=102;
    next.open_quantity_lots=1;
    assert(risk.admit(3,next).status==risk::AdmissionStatusV1::CorrectionPending);
    assert(risk::ExternalCorrectionReconcilerV1::reconcile(
        risk,oms,original,successor,corrections,recovery,1,*partial,reverse)==
        risk::CorrectionReconcileStatusV1::Applied);
    assert(!settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,early_position,{correction_location},
        {&original,&successor},opened_correction));
    positions::DurablePositionCheckpointV2 pending_position(
        dir/"pending.gpc2",79);
    assert(!pending_position.capture(1,*manifest,registry,oms,
        {correction_location},{&original,&successor},opened_correction));
    assert(!risk.verified_correction_binding(
        reverse,{&successor,&corrections,&recovery,&oms}));
    assert(successor.classify_raw_correction(reverse,corrections)==
           execution::RawCorrectionClassificationStatusV1::Classified);
    const auto verified=risk.verified_correction_binding(
        reverse,{&successor,&corrections,&recovery,&oms});
    assert(verified && verified->risk_token==1 &&
           verified->oms_command_id==98 &&
           verified->source_prefix.sequence==reverse.producer_sequence);
    {
      runtime::HotPathIoScopeV1 owner_scope;
      assert(!risk.verified_correction_binding(
          reverse,{&successor,&corrections,&recovery,&oms}));
    }
    auto wrong_event=reverse;
    ++wrong_event.producer_sequence;
    assert(!risk.verified_correction_binding(
        wrong_event,{&successor,&corrections,&recovery,&oms}));
    assert(risk.reserved_lots({1,10,99})==6);
    assert(risk.admit(3,next).status==risk::AdmissionStatusV1::LimitExceeded);
    assert(risk.oms_consistent(oms));
    assert(oms.snapshot(1,901)->executed==1 &&
           original.last_durable_sequence()==2 &&
           successor.last_classified_sequence()==2);
    assert(risk.reserved_lots({1,10,99}).value()-3+
           oms.snapshot(1,901)->executed==4);
    const auto cancelled=oms.snapshot_hold(1,801);
    assert(cancelled && cancelled->lots==0 &&
           cancelled->cancelled_lots==3 && cancelled->cancel_confirmed);
    risk::DurableRiskConsumerCheckpointV1 checkpoint(checkpoint_path,77);
    assert(checkpoint.healthy());
    assert(checkpoint.capture(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    positions::DurablePositionCheckpointV2 position(position_path,78);
    assert(position.capture(1,*manifest,registry,oms,{correction_location},
        {&original,&successor},opened_correction));
    const auto before_restart=settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position,{correction_location},
        {&original,&successor},opened_correction);
    assert(before_restart && before_restart->lines().size()==2 &&
           before_restart->lines()[0].effective_lots==0 &&
           before_restart->lines()[1].effective_lots==1);
  }
  const auto child=::fork();
  assert(child>=0);
  if (child==0) {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    oms::DurableReservationLedger oms(oms_path);
    execution::DurableCorrectionJournalV2 corrections(correction_path,
        execution::CorrectionJournalOpenModeV2::RecoverExisting,correction_file);
    execution_flow::DurableCorrectionRecoveryV2 recovery(recovery_path);
    const risk::RiskCorrectionEvidenceV1 evidence{
        nullptr,&corrections,&recovery,&oms};
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting,{evidence});
    auto sources=execution_flow::open_registered_sources(registry);
    assert(sources && sources->size()==2);
    auto& original=*(*sources)[0];
    auto& successor=*(*sources)[1];
    assert(original.path()==original_path && successor.path()==successor_path);
    risk::DurableRiskConsumerCheckpointV1 checkpoint(checkpoint_path,77,
        risk::RiskConsumerCheckpointOpenModeV1::RecoverExisting);
    assert(risk.healthy() && checkpoint.healthy());
    ems::DurableRouteOutboxV1 outbox(outbox_path,ems::OutboxOpenModeV1::RecoverExisting);
    assert(outbox.healthy() && outbox.state(70)==ems::RouteHandoffStateV1::HandoffUnknown);
    const auto claim=outbox.claim(70,risk,oms,*manifest,registry,*sources);
    assert(claim.status==ems::OutboxClaimStatusV1::Unknown && !claim.plan);
    const auto partial=original.ledger().find(partial_event);
    const auto late_fill=successor.ledger().find(late_event);
    assert(partial && late_fill && partial->envelope.causation_id==70 &&
           late_fill->envelope.causation_id==70);
    assert(risk.verified_correction_binding(
        reverse,{&successor,&corrections,&recovery,&oms}));
    assert(risk.reserved_lots({1,10,99})==6);
    assert(oms.snapshot(1,901)->executed==1 &&
           original.last_durable_sequence()==2 &&
           successor.last_classified_sequence()==2);
    assert(risk.reserved_lots({1,10,99}).value()-3+
           oms.snapshot(1,901)->executed==4);
    assert(checkpoint.verify(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    positions::DurablePositionCheckpointV2 position(position_path,78,
        positions::PositionCheckpointOpenModeV2::RecoverExisting);
    const positions::CorrectionSourceLocationV2 correction_location{
        successor_stream,correction_path,recovery_path};
    const std::vector<positions::OpenedCorrectionSourceV2> opened_correction{
        {successor_stream,&corrections,&recovery}};
    assert(position.verify(*manifest,registry,oms,{correction_location},
        {&original,&successor},opened_correction));
    const auto projected=positions::PositionDeltaProjectionV2::rebuild_opened(
        *manifest,registry,oms,{correction_location},{&original,&successor},
        opened_correction);
    assert(projected && projected->delta_lots(1,10,99)==1);
    const auto handoff=settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position,{correction_location},
        {&original,&successor},opened_correction);
    assert(handoff && handoff->lines().size()==2 &&
           handoff->lines()[0].original.execution_id==500 &&
           handoff->lines()[0].effective_lots==0 &&
           !handoff->lines()[0].effective_price_ticks &&
           handoff->lines()[0].correction &&
           handoff->lines()[0].correction->correction_id==900 &&
           handoff->lines()[1].original.execution_id==501 &&
           handoff->lines()[1].effective_lots==1 &&
           !handoff->lines()[1].correction &&
           handoff->snapshot_token().sources.size()==2);
    const auto& combined=handoff->position_snapshot();
    assert(combined.checkpoint.cut==handoff->checkpoint_cut() &&
           combined.manifest.path==manifest_path &&
           combined.manifest.cut==manifest->fingerprint() &&
           combined.registry.path==registry_path && combined.oms.path==oms_path &&
           combined.sources.size()==2 && combined.position_lots(1,10,99)==1 &&
           !combined.position_lots(1,10,100));
    assert(combined.sources[0].ingress.path==original_path &&
           !combined.sources[0].correction && !combined.sources[0].recovery &&
           combined.sources[1].ingress.path==successor_path &&
           combined.sources[1].correction &&
           combined.sources[1].correction->path==correction_path &&
           combined.sources[1].recovery &&
           combined.sources[1].recovery->path==recovery_path);
    for (std::size_t i=0;i<combined.sources.size();++i) {
      const auto wal=(*sources)[i]->validated_wal_cut();
      assert(wal && combined.sources[i].ingress.cut[2]==wal->first &&
             combined.sources[i].ingress.cut[3]==wal->second);
    }
    assert(combined.token.sources[0].classified_sequence==2 &&
           combined.token.sources[1].classified_sequence==2);
    assert(combined.sources[1].correction->cut==
               corrections.validated_durable_fingerprint(reverse) &&
           combined.sources[1].recovery->cut==recovery.validated_checkpoint_fingerprint() &&
           combined.oms.cut==oms.validated_journal_cut());
    // Alter bytes in place without moving the open OMS inode or changing length.
    {
      const int fd=::open(oms_path.c_str(),O_RDWR|O_CLOEXEC);
      assert(fd>=0);
      std::uint8_t original_byte{};
      assert(::pread(fd,&original_byte,1,12)==1);
      const auto changed_byte=static_cast<std::uint8_t>(original_byte^1);
      assert(::pwrite(fd,&changed_byte,1,12)==1 && ::fsync(fd)==0);
      assert(!oms.validated_journal_cut() &&
             !position.read_verified_snapshot(*manifest,registry,oms,
                 {correction_location},{&original,&successor},opened_correction));
      assert(::pwrite(fd,&original_byte,1,12)==1 && ::fsync(fd)==0 && ::close(fd)==0);
      assert(oms.validated_journal_cut()==combined.oms.cut);
    }
    auto wrong_location=correction_location;
    wrong_location.stream=original_stream;
    assert(!settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position,{wrong_location},
        {&original,&successor},opened_correction));
    assert(risk::ExternalFillReconcilerV1::apply(
        risk,oms,successor,1,801,97,*late_fill)==
        risk::FillReconcileStatusV1::Replay);
    assert(risk::ExternalCorrectionReconcilerV1::reconcile(
        risk,oms,original,successor,corrections,recovery,1,*partial,reverse)==
        risk::CorrectionReconcileStatusV1::Replay);
    assert(risk.reserved_lots({1,10,99})==6);
    assert(checkpoint.verify(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    assert(position.verify(*manifest,registry,oms,{correction_location},
        {&original,&successor},opened_correction));
    const auto cancelled=oms.snapshot_hold(1,801);
    assert(cancelled && cancelled->lots==0 &&
           cancelled->cancelled_lots==3 && cancelled->cancel_confirmed);
    const auto moved=std::filesystem::path(successor_path.string()+".moved");
    std::filesystem::rename(successor_path,moved);
    std::filesystem::copy_file(moved,successor_path);
    assert(!position.read_verified_snapshot(*manifest,registry,oms,
        {correction_location},{&original,&successor},opened_correction));
    assert(!risk.verified_correction_binding(
        reverse,{&successor,&corrections,&recovery,&oms}));
    assert(!settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position,{correction_location},
        {&original,&successor},opened_correction));
    assert(!checkpoint.verify(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    std::filesystem::remove(successor_path);
    std::filesystem::rename(moved,successor_path);
    assert(checkpoint.verify(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    const auto moved_correction=
        std::filesystem::path(correction_path.string()+".moved");
    std::filesystem::rename(correction_path,moved_correction);
    std::filesystem::copy_file(moved_correction,correction_path);
    assert(!risk.verified_correction_binding(
        reverse,{&successor,&corrections,&recovery,&oms}));
    assert(!settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position,{correction_location},
        {&original,&successor},opened_correction));
    std::filesystem::remove(correction_path);
    std::filesystem::rename(moved_correction,correction_path);
    assert(settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position,{correction_location},
        {&original,&successor},opened_correction));
    auto next=first;
    next.intent_id=103;
    next.open_quantity_lots=1;
    assert(risk.admit(4,next).status==risk::AdmissionStatusV1::LimitExceeded);
    assert(!checkpoint.verify(*manifest,registry,risk,oms,
        {&original,&successor},{{&corrections,&recovery}}));
    assert(oms.add({1,902,1,10,7,99,1,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(!settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position,{correction_location},
        {&original,&successor},opened_correction));
    assert(position.capture(1,*manifest,registry,oms,{correction_location},
        {&original,&successor},opened_correction));
    assert(settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position,{correction_location},
        {&original,&successor},opened_correction));
    auto later_correction=reverse;
    later_correction.correction_id=901;
    later_correction.producer_sequence=3;
    later_correction.source_event_id=704;
    later_correction.source_key.event_id=704;
    later_correction.target.execution_id=501;
    later_correction.target_source_event_id=703;
    later_correction.target_source_key={1,90,7,43,703};
    assert(corrections.commit(later_correction)==
           execution::CorrectionStatusV2::DurableCommitted);
    assert(risk.verified_correction_binding(
        reverse,{&successor,&corrections,&recovery,&oms}));
    assert(!risk.verified_correction_binding(
        later_correction,{&successor,&corrections,&recovery,&oms}));
    assert(successor.append_non_economic({705,1,7,90,3,0,0,1}).ack==
           execution::AckLevel::BusinessApplied);
    const auto historical_binding=risk.verified_correction_binding(
        reverse,{&successor,&corrections,&recovery,&oms});
    assert(successor.last_classified_sequence()==3 && historical_binding &&
           historical_binding->source_prefix.sequence==2);
    const execution::IngressStreamV1 third_stream{1,80,7,1};
    execution::ExecutionIngressJournal third(dir/"third.gtw",third_stream);
    assert(third.healthy() && registry.register_source(third));
    assert(!settlement::SettlementFactHandoffV1::read(
        *manifest,registry,oms,position,{correction_location},
        {&original,&successor},opened_correction));
    const auto recovered_buy_hold=oms.snapshot_hold(1,811);
    const auto recovered_sell_hold=oms.snapshot_hold(1,812);
    if (internal_won) {
      assert(recovered_buy_hold && recovered_buy_hold->lots==0 &&
             recovered_sell_hold && recovered_sell_hold->lots==0);
      assert(oms.command_id_used(1,91)==true);
      assert(oms.reserve_external(91,1,901,1,801,1)==oms::Status::IdempotencyConflict);
      assert(oms.reserve_external(91,1,901,1,801,4)==oms::Status::NoCapacity);
    } else {
      assert(!recovered_buy_hold && !recovered_sell_hold);
      assert(oms.command_id_used(1,110)==true);
      assert(oms.reserve_pair(110,1,901,1,903,1,811,812,1)==
             oms::Status::IdempotencyConflict);
      assert(oms.reserve_pair(110,1,901,1,903,1,811,812,2)==
             oms::Status::NoCapacity);
    }
    assert(oms.snapshot(1,901)->executed==1 &&
           oms.snapshot(1,901)->external==0 && oms.snapshot(1,901)->internal==0 &&
           oms.snapshot(1,903)->internal==0);
    ::_exit(0);
  }
  int child_status{};
  assert(::waitpid(child,&child_status,0)==child &&
         WIFEXITED(child_status) && WEXITSTATUS(child_status)==0);
  std::filesystem::remove_all(dir);
}

#include <gtrader/ems/route_planner_v1.hpp>
#include <gtrader/execution_flow/source_manifest.hpp>
#include <gtrader/risk/external_cancel_reconciler_v1.hpp>
#include <gtrader/risk/external_fill_reconciler_v1.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <barrier>
#include <cassert>
#include <csignal>
#include <filesystem>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

void scenario(int gap, bool late_fill_during_recovery=false) {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-cancel-reconcile-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto risk_path=dir/"risk.grk";
  const auto oms_path=dir/"oms.omj";
  const execution::IngressStreamV1 stream_a{1,94,11,46};
  const execution::IngressStreamV1 stream_b{1,95,12,47};
  const contracts::ExecutionIntentV1 first{
      100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
  const contracts::ExecutionIntentV1 second{
      101,1,10,300,7,99,contracts::Side::Buy,100,1,0};
  const contracts::ExternalCancelConfirmedV1 cancel{
      {901,1,11,94,1,301,1001,1},7,5001,8001,12,
      10,701,1,711,99,contracts::Side::Buy,4};
  const execution::TradeReportV1 late_fill{
      {902,1,12,95,1,301,1001,1},9001,701,1,10,5001,7,99,
      contracts::Side::Buy,2,100};
  {
    execution::ExecutionIngressJournal a(dir/"a.gtw",stream_a);
    execution::ExecutionIngressJournal b(dir/"b.gtw",stream_b);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(a.healthy() && b.healthy());
    assert(registry.register_source(a) && registry.register_source(b));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream_a,stream_b}));
  }
  execution_flow::DurableIngressSourceRegistry registry(
      registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
  const auto manifest=execution_flow::DurableSourceManifestV1::recover(
      manifest_path);
  assert(registry.healthy() && manifest);
  const auto writer=late_fill_during_recovery ? ::fork() : 0;
  assert(writer>=0);
  if (writer==0) {
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry);
    oms::DurableReservationLedger oms(oms_path);
    auto sources=execution_flow::open_registered_sources(registry);
    assert(risk.healthy() && oms.healthy() && sources && sources->size()==2);
    assert(risk.set_limit({1,10,99},5));
    const auto a=risk.admit(1,first).admission;
    const auto b=risk.admit(2,second).admission;
    assert(a && b && risk.bind_route(a->token,701,1,711));
    assert(oms.add({1,701,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
    assert(oms.reserve_external(11,1,701,1,711,4)==oms::Status::Ok);
    assert(oms.request_cancel_external(12,1,711)==oms::Status::Ok);
    assert(oms.add({1,702,1,10,7,99,1,contracts::Side::Buy})==oms::Status::Ok);
    assert(oms.reserve_external(21,1,702,1,712,1)==oms::Status::Ok);
    auto routed=second;
    routed.risk_admission_token=b->token;
    assert((*sources)[0]->append_cancel_confirmed(cancel).ack==
           execution::AckLevel::BusinessApplied);
    assert(!ems::RoutePlannerV1::plan(70,routed,*b,risk,oms,*manifest,
        registry,*sources,702,1,712));
    const auto owner_hold=oms.snapshot_hold(1,711);
    const auto owner_reserved=risk.reserved_lots({1,10,99});
    assert(owner_hold && owner_reserved && owner_hold->lots==4 &&
           *owner_reserved==5);
    {
      runtime::HotPathIoScopeV1 owner_scope;
      const auto owner_result=risk::ExternalCancelReconcilerV1::
          apply_all_discovered(risk,oms,*sources);
      assert(owner_result.status==
             risk::CancelBatchStatusV1::ForbiddenHotPath);
    }
    const auto after_owner_hold=oms.snapshot_hold(1,711);
    assert(after_owner_hold && after_owner_hold->lots==owner_hold->lots &&
           risk.reserved_lots({1,10,99})==owner_reserved);
    assert(risk::ExternalCancelReconcilerV1::apply_all_discovered(
        risk,oms,*sources).status==risk::CancelBatchStatusV1::ScanUnavailable);
    assert(oms.snapshot_hold(1,711)->lots==4);
    assert(risk.register_cancel(a->token,13,cancel,oms,*(*sources)[0]));
    auto pending=risk.discover_unreconciled_cancels(oms,*sources);
    assert(pending && pending->size()==1 &&
           pending->front().side==risk::PendingCancelSideV1::MissingBoth);
    execution_flow::OpenedIngressSourcesV1 incomplete;
    incomplete.push_back(std::move((*sources)[0]));
    assert(!risk.discover_unreconciled_cancels(oms,incomplete));
    (*sources)[0]=std::move(incomplete[0]);
    if (gap==0) {
      const auto moved=dir/"old-a.gtw";
      std::filesystem::rename(dir/"a.gtw",moved);
      std::filesystem::copy_file(moved,dir/"a.gtw");
      assert(!risk.discover_unreconciled_cancels(oms,*sources));
      assert(risk::ExternalCancelReconcilerV1::apply_all_discovered(
          risk,oms,*sources).status==
          risk::CancelBatchStatusV1::ScanUnavailable);
      std::filesystem::remove(dir/"a.gtw");
      std::filesystem::rename(moved,dir/"a.gtw");
    }
    if (gap==5) {
      const execution::TradeReportV1 intervening{
          {902,1,12,95,1,301,1001,1},9001,701,1,10,5001,7,99,
          contracts::Side::Buy,1,100};
      assert((*sources)[1]->append(intervening).ack==
             execution::AckLevel::BusinessApplied);
      assert(oms.apply_external_fill_v2(14,1,7,5001,711,9001,1)==
             oms::Status::Ok);
      assert(!risk.discover_unreconciled_cancels(oms,*sources));
      assert(risk::ExternalCancelReconcilerV1::apply_all_discovered(
          risk,oms,*sources).status==
          risk::CancelBatchStatusV1::ScanUnavailable);
      assert(risk.reserved_lots({1,10,99})==5);
    }
    if (gap!=4 && gap!=5) {
      if (gap==1 || gap==3)
        assert(oms.confirm_cancel_external_v2(13,cancel)==oms::Status::Ok);
      if (gap==2 || gap==3)
        assert(risk.transfer_cancel(a->token,cancel,*(*sources)[0])==
               risk::CancelStatusV1::Applied);
      pending=risk.discover_unreconciled_cancels(oms,*sources);
      assert(pending && pending->size()==(gap==3 ? 0U : 1U));
      if (gap==0)
        assert(pending->front().side==risk::PendingCancelSideV1::MissingBoth);
      if (gap==1)
        assert(pending->front().side==risk::PendingCancelSideV1::OmsOnly);
      if (gap==2)
        assert(pending->front().side==risk::PendingCancelSideV1::RiskOnly);
      if (gap!=3)
        assert(!ems::RoutePlannerV1::plan(70,routed,*b,risk,oms,*manifest,
            registry,*sources,702,1,712));
      if (!late_fill_during_recovery) {
        const auto result=risk::ExternalCancelReconcilerV1::apply_all_discovered(
            risk,oms,*sources);
        assert(result.status==risk::CancelBatchStatusV1::Converged &&
               result.completed==(gap==3 ? 0U : 1U));
        assert(risk.reserved_lots({1,10,99})==5);
        assert(risk.oms_consistent(oms));
        assert(ems::RoutePlannerV1::plan(70,routed,*b,risk,oms,*manifest,
            registry,*sources,702,1,712));
      }
      if (gap==0) {
        assert((*sources)[1]->append(late_fill).ack==
               execution::AckLevel::BusinessApplied);
        assert(!ems::RoutePlannerV1::plan(71,routed,*b,risk,oms,*manifest,
            registry,*sources,702,1,712));
        assert(risk::ExternalFillReconcilerV1::apply(
            risk,oms,*(*sources)[1],a->token,711,14,late_fill)==
            risk::FillReconcileStatusV1::Applied);
        assert(risk.reserved_lots({1,10,99})==3);
        assert(risk.oms_consistent(oms));
        assert(ems::RoutePlannerV1::plan(71,routed,*b,risk,oms,*manifest,
            registry,*sources,702,1,712));
      }
    }
    if (late_fill_during_recovery) {
      ::raise(SIGKILL);
      ::_exit(1);
    }
  }
  if (late_fill_during_recovery) {
    int status{};
    assert(::waitpid(writer,&status,0)==writer);
    assert(WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
  }
  {
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    auto sources=execution_flow::open_registered_sources(registry);
    assert(risk.healthy() && oms.healthy() && sources);
    auto pending=risk.discover_unreconciled_cancels(oms,*sources);
    if (late_fill_during_recovery) {
      assert(pending && pending->size()==1);
      const auto expected=gap==1 ? risk::PendingCancelSideV1::OmsOnly :
          (gap==2 ? risk::PendingCancelSideV1::RiskOnly :
                    risk::PendingCancelSideV1::MissingBoth);
      assert(pending->front().side==expected);
      assert((*sources)[1]->append(late_fill).ack==
             execution::AckLevel::BusinessApplied);
      const auto oms_cut=oms.journal_position();
      const auto risk_cut=risk.journal_position();
      const auto ingress_cut=(*sources)[1]->validated_wal_cut();
      assert(oms_cut && risk_cut && ingress_cut);
      const auto apply_fill=[&] {
        return risk::ExternalFillReconcilerV1::apply(
            risk,oms,*(*sources)[1],1,711,14,late_fill);
      };
      const auto waiting=apply_fill();
      assert(oms.journal_position()==oms_cut && risk.journal_position()==risk_cut);
      assert(waiting==risk::FillReconcileStatusV1::RiskRejected);
      std::barrier ready(2);
      auto raced_fill=risk::FillReconcileStatusV1::Invalid;
      std::thread fill_worker([&] {
        ready.arrive_and_wait();
        raced_fill=apply_fill();
      });
      ready.arrive_and_wait();
      const auto result=risk::ExternalCancelReconcilerV1::apply_all_discovered(
          risk,oms,*sources);
      fill_worker.join();
      assert(result.status==risk::CancelBatchStatusV1::Converged &&
             result.completed==1);
      if (raced_fill==risk::FillReconcileStatusV1::RiskRejected)
        assert(apply_fill()==risk::FillReconcileStatusV1::Applied);
      else
        assert(raced_fill==risk::FillReconcileStatusV1::Applied);
      assert(apply_fill()==risk::FillReconcileStatusV1::Replay);
      assert((*sources)[1]->validated_wal_cut()==ingress_cut);
      assert(oms.snapshot(1,701)->executed==2);
      assert(oms.snapshot_hold(1,711)->cancelled_lots==2);
      assert(risk.reserved_lots({1,10,99})==3 && risk.oms_consistent(oms));
      pending=risk.discover_unreconciled_cancels(oms,*sources);
    } else if (gap==5) {
      assert(!pending);
    } else if (gap==4) {
      assert(pending && pending->size()==1 &&
             pending->front().side==risk::PendingCancelSideV1::MissingBoth);
      const auto result=risk::ExternalCancelReconcilerV1::apply_all_discovered(
          risk,oms,*sources);
      assert(result.status==risk::CancelBatchStatusV1::Converged &&
             result.completed==1);
      pending=risk.discover_unreconciled_cancels(oms,*sources);
    }
    if (gap!=5) {
      assert(pending && pending->empty());
      assert(risk::ExternalCancelReconcilerV1::apply_all_discovered(
          risk,oms,*sources).status==risk::CancelBatchStatusV1::Converged);
    }
  }
  if (late_fill_during_recovery) {
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry,
        risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    auto sources=execution_flow::open_registered_sources(registry);
    assert(risk.healthy() && oms.healthy() && sources && sources->size()==2);
    const auto oms_cut=oms.journal_position();
    const auto risk_cut=risk.journal_position();
    assert(oms_cut && risk_cut);
    assert(risk::ExternalFillReconcilerV1::apply(
        risk,oms,*(*sources)[1],1,711,14,late_fill)==
        risk::FillReconcileStatusV1::Replay);
    assert(oms.journal_position()==oms_cut && risk.journal_position()==risk_cut);
    assert(oms.snapshot(1,701)->executed==2 &&
           oms.snapshot_hold(1,711)->cancelled_lots==2);
    assert(risk.reserved_lots({1,10,99})==3 && risk.oms_consistent(oms));
  }
  std::filesystem::remove_all(dir);
}

int main() {
  for (int gap=0;gap<6;++gap) scenario(gap);
  for (const int gap : {1,2,4}) scenario(gap,true);
}

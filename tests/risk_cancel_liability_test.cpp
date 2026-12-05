#include <gtrader/risk/durable_quantity_risk_ledger_v1.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>
#include "durable_risk_trace_marker.hpp"

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <fcntl.h>
#include <unistd.h>

int main() {
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-risk-cancel-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const std::filesystem::path dir(pattern);
  const auto ingress_path=dir/"ingress.gtw";
  const auto registry_path=dir/"sources.gts";
  const auto manifest_path=dir/"sources.gtm";
  const auto risk_path=dir/"risk.grk";
  const auto oms_path=dir/"oms.omj";
  const execution::IngressStreamV1 stream{1,94,11,46};
  const contracts::ExecutionIntentV1 intent{
      100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
  const contracts::ExternalCancelConfirmedV1 cancel{
      {901,1,11,94,1,301,1001,1},7,5001,8001,12,
      10,701,1,711,99,contracts::Side::Buy,4};
  const execution::TradeReportV1 late_fill{
      {902,1,11,94,2,301,1001,1},9001,701,1,10,5001,7,99,
      contracts::Side::Buy,2,100};
  {
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    execution_flow::DurableIngressSourceRegistry registry(registry_path);
    assert(ingress.healthy() && registry.register_source(ingress));
    assert(execution_flow::DurableSourceManifestV1::publish(
        manifest_path,1,registry,{stream}));
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(registry.healthy() && manifest);
    risk::DurableQuantityRiskLedgerV1 risk(risk_path,*manifest,registry);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(ingress.healthy() && risk.healthy() && oms.healthy());
    assert(risk.set_limit({1,10,99},5));
    const auto admission=risk.admit(1,intent);
    assert(admission.admission && admission.admission->token==1);
    assert(risk.bind_route(1,701,1,711));
    assert(oms.add({1,701,1,10,7,99,4,contracts::Side::Buy})==
           oms::Status::Ok);
    assert(oms.reserve_external(11,1,701,1,711,4)==oms::Status::Ok);
    assert(oms.request_cancel_external(12,1,711)==oms::Status::Ok);
    const auto risk_cut=risk.journal_position();
    const auto reserved_before=risk.reserved_lots({1,10,99});
    const auto forbidden_risk_path=dir/"owner-scope-risk.grk";
    std::unique_ptr<risk::DurableQuantityRiskLedgerV1> forbidden_risk;
    assert(risk_cut && reserved_before==4);
    trace_durable_risk_owner_window("ledger_api",true);
    {
      runtime::HotPathIoScopeV1 owner_scope;
      if (std::getenv("GTRADER_TRACE_INJECT_RISK_IO")) {
        const int injected=::open("/dev/null",O_RDONLY|O_CLOEXEC);
        assert(injected>=0 && ::close(injected)==0);
      }
      forbidden_risk=std::make_unique<risk::DurableQuantityRiskLedgerV1>(
          forbidden_risk_path,*manifest,registry);
      assert(!forbidden_risk->healthy() &&
             forbidden_risk->status()==
                 risk::RiskJournalStatusV1::SourceUnavailable);
      auto next_intent=intent;
      next_intent.intent_id=101;
      assert(!risk.path_identity_matches());
      assert(!risk.journal_position());
      assert(!risk.matches_source_generation(*manifest,registry));
      assert(!risk.verifies(*admission.admission,intent));
      assert(!risk.set_limit({1,10,99},6));
      assert(risk.admit(2,next_intent).status==
             risk::AdmissionStatusV1::DurabilityError);
      assert(!risk.bind_route(1,701,1,712));
      assert(!risk.route_matches(1,701,1,711));
      assert(!risk.fill_match(1,1,7,99,9001,2));
      assert(!risk.oms_consistent(oms));
      assert(!risk.applied_corrections_snapshot());
      assert(!risk.reserved_lots({1,10,99}));
      assert(!risk.liabilities_snapshot());
      assert(!risk.replay_liabilities_snapshot(oms,{&ingress},{}));
      assert(risk.consume_fill(1,late_fill,ingress)==
             risk::ConsumeStatusV1::UnconfirmedFact);
      assert(!risk.register_fill(1,13,late_fill,oms,ingress));
      assert(risk.healthy());
    }
    trace_durable_risk_owner_window("ledger_api",false);
    assert(!std::filesystem::exists(forbidden_risk_path));
    forbidden_risk.reset();
    assert(risk.journal_position()==risk_cut &&
           risk.reserved_lots({1,10,99})==reserved_before &&
           risk.route_matches(1,701,1,711));
    assert(risk.transfer_cancel(1,cancel,ingress)==
           risk::CancelStatusV1::UnconfirmedFact);
    assert(!risk.register_cancel(1,13,cancel,oms,ingress));
    assert(ingress.append_cancel_confirmed(cancel).ack==
           execution::AckLevel::BusinessApplied);
    assert(risk.register_cancel(1,13,cancel,oms,ingress));
    const auto registered_cancel_cut=risk.journal_position();
    assert(registered_cancel_cut);
    trace_durable_risk_owner_window("cancel_register",true);
    {
      runtime::HotPathIoScopeV1 owner_scope;
      assert(!risk.register_cancel(1,13,cancel,oms,ingress));
      assert(risk.transfer_cancel(1,cancel,ingress)==
             risk::CancelStatusV1::UnconfirmedFact);
      assert(risk.healthy());
    }
    trace_durable_risk_owner_window("cancel_register",false);
    assert(risk.journal_position()==registered_cancel_cut &&
           risk.register_cancel(1,13,cancel,oms,ingress));
    assert(risk.register_cancel(1,13,cancel,oms,ingress));
    assert(!risk.oms_consistent(oms));
    auto conflict=cancel;
    conflict.cancelled_lots=3;
    assert(!risk.register_cancel(1,13,conflict,oms,ingress));
    assert(ingress.append(late_fill).ack==execution::AckLevel::BusinessApplied);
    assert(!risk.register_fill(1,13,late_fill,oms,ingress));
    const auto wrong_oms_path=dir/"wrong-oms.omj";
    std::filesystem::copy_file(oms_path,wrong_oms_path);
    {
      oms::DurableReservationLedger wrong_oms(wrong_oms_path);
      auto wrong_fact=cancel;
      wrong_fact.cancel_ack_id=8002;
      wrong_fact.envelope.event_id=903;
      assert(wrong_oms.healthy());
      assert(wrong_oms.confirm_cancel_external_v2(13,wrong_fact)==
             oms::Status::Ok);
      assert(!risk.oms_consistent(wrong_oms));
    }
    assert(oms.confirm_cancel_external_v2(13,cancel)==oms::Status::Ok);
    assert(!risk.oms_consistent(oms));
    const auto transfer_cancel_cut=risk.journal_position();
    assert(transfer_cancel_cut && risk.reserved_lots({1,10,99})==4);
    trace_durable_risk_owner_window("cancel_transfer",true);
    {
      runtime::HotPathIoScopeV1 owner_scope;
      assert(risk.transfer_cancel(1,cancel,ingress)==
             risk::CancelStatusV1::UnconfirmedFact);
      assert(risk.healthy());
    }
    trace_durable_risk_owner_window("cancel_transfer",false);
    assert(risk.journal_position()==transfer_cancel_cut &&
           risk.reserved_lots({1,10,99})==4);
    assert(risk.transfer_cancel(1,cancel,ingress)==
           risk::CancelStatusV1::Applied);
    assert(risk.transfer_cancel(1,cancel,ingress)==
           risk::CancelStatusV1::Replay);
    assert(risk.reserved_lots({1,10,99})==4);
    assert(risk.oms_consistent(oms));
    const auto cancel_file=ingress.file_identity();
    const auto cancel_prefix=ingress.validated_classified_prefix_cut(1);
    assert(cancel_file && cancel_prefix);
    assert(risk.verified_cancel_binding(cancel,oms,ingress,stream,
        *cancel_file,*cancel_prefix));
    auto wrong_prefix=*cancel_prefix;
    ++wrong_prefix.byte_size;
    assert(!risk.verified_cancel_binding(cancel,oms,ingress,stream,
        *cancel_file,wrong_prefix));
    for (const auto& path:{oms_path,risk_path}) {
      const int fd=::open(path.c_str(),O_RDWR|O_CLOEXEC);
      char saved{};
      assert(fd>=0 && ::pread(fd,&saved,1,12)==1);
      const char changed=static_cast<char>(saved^1);
      assert(::pwrite(fd,&changed,1,12)==1 && ::fsync(fd)==0);
      const bool accepted=risk.verified_cancel_binding(cancel,oms,ingress,stream,
          *cancel_file,*cancel_prefix).has_value();
      assert(::pwrite(fd,&saved,1,12)==1 && ::fsync(fd)==0 && ::close(fd)==0);
      assert(!accepted);
      assert(risk.verified_cancel_binding(cancel,oms,ingress,stream,
          *cancel_file,*cancel_prefix));
    }
    {
      oms::DurableReservationLedger wrong_oms(wrong_oms_path);
      assert(wrong_oms.healthy() && !risk.oms_consistent(wrong_oms));
    }
    auto next=intent;
    next.intent_id=101;
    next.open_quantity_lots=2;
    assert(risk.admit(2,next).status==risk::AdmissionStatusV1::LimitExceeded);
    assert(ingress.append(late_fill).status==
           execution::IngressAppendStatus::Replay);
    assert(oms.apply_external_fill_v2(14,1,7,5001,711,9001,2)==
           oms::Status::Ok);
    assert(risk.consume_fill(1,late_fill,ingress)==
           risk::ConsumeStatusV1::Applied);
    {
      std::ifstream journal(risk_path,std::ios::binary);
      const auto size=std::filesystem::file_size(risk_path);
      assert(size>=212);
      journal.seekg(static_cast<std::streamoff>(size-212+10));
      char kind[2]{};
      journal.read(kind,2);
      assert(journal && kind[0]==0 && kind[1]==8);
    }
    assert(risk.consume_fill(1,late_fill,ingress)==
           risk::ConsumeStatusV1::Replay);
    assert(risk.reserved_lots({1,10,99})==2);
    assert(risk.oms_consistent(oms));
    auto overfill=late_fill;
    overfill.envelope.event_id=903;
    overfill.envelope.producer_sequence=3;
    overfill.execution_id=9002;
    overfill.quantity_lots=3;
    assert(ingress.append(overfill).ack==execution::AckLevel::BusinessApplied);
    assert(risk.consume_fill(1,overfill,ingress)==
           risk::ConsumeStatusV1::Overfill);
    assert(risk.reserved_lots({1,10,99})==2);
  }
  {
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest && registry.healthy());
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    oms::DurableReservationLedger oms(oms_path);
    execution::ExecutionIngressJournal ingress(
        ingress_path,stream,{},execution::IngressOpenMode::RecoverExisting);
    assert(risk.healthy() && oms.healthy() && ingress.healthy());
    assert(risk.reserved_lots({1,10,99})==2);
    assert(risk.oms_consistent(oms));
    assert(risk.transfer_cancel(1,cancel,ingress)==
           risk::CancelStatusV1::Replay);
    assert(risk.consume_fill(1,late_fill,ingress)==
           risk::ConsumeStatusV1::Replay);
  }
  {
    const auto old=dir/"old-ingress.gtw";
    std::filesystem::rename(ingress_path,old);
    std::filesystem::copy_file(old,ingress_path);
    execution_flow::DurableIngressSourceRegistry registry(
        registry_path,execution_flow::SourceRegistryOpenMode::RecoverExisting);
    const auto manifest=execution_flow::DurableSourceManifestV1::recover(
        manifest_path);
    assert(manifest);
    risk::DurableQuantityRiskLedgerV1 risk(
        risk_path,*manifest,registry,risk::RiskJournalOpenModeV1::RecoverExisting);
    assert(!risk.healthy() &&
           risk.status()==risk::RiskJournalStatusV1::SourceUnavailable);
    std::filesystem::remove(ingress_path);
    std::filesystem::rename(old,ingress_path);
  }
  std::filesystem::remove_all(dir);
}

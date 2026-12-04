#include <gtrader/risk/quantity_risk_ledger_v1.hpp>
#include <gtrader/execution/ingress_journal.hpp>
#include <gtrader/oms/durable_reservation_ledger.hpp>
#include <gtrader/execution/correction_v2.hpp>
#include <gtrader/runtime/hot_path_io_guard_v1.hpp>

#include <cassert>
#include <filesystem>
#include <string>
#include <unistd.h>

int main() {
  namespace fs=std::filesystem;
  using namespace gtrader;
  std::string pattern="/tmp/gtrader-risk-correction-XXXXXX";
  assert(::mkdtemp(pattern.data()));
  const fs::path dir(pattern);
  const execution::IngressStreamV1 stream{1,90,7,42};
  const contracts::ExecutionIntentV1 intent{
      100,1,10,300,7,99,contracts::Side::Buy,100,4,0};
  const execution::TradeReportV1 fill{
      {700,1,7,90,1,100,70,1},500,901,1,10,4001,7,99,
      contracts::Side::Buy,4,90};
  auto correction=[&](execution::CorrectionKindV2 kind,
                      std::uint64_t id) {
    execution::ExecutionCorrectionV2 event{
        701,1,7,90,42,2,id,700,{1,7,4001,500},0,1,kind};
    event.source_key={1,90,7,42,701};
    event.target_source_key={1,90,7,42,700};
    return event;
  };
  {
    const auto ingress_path=dir/"hot-path.gtw";
    int authority_checks=0;
    {
      execution::ExecutionIngressJournal writer(ingress_path,stream);
      assert(writer.healthy());
      assert(writer.append(fill).ack==execution::AckLevel::BusinessApplied);
    }
    execution::ExecutionIngressJournal ingress(ingress_path,stream,{},
        execution::IngressOpenMode::RecoverExisting,{},
        [&](const execution::TradeReportV1&) {
          ++authority_checks;
          return true;
        });
    risk::QuantityRiskLedgerV1 risk;
    assert(ingress.healthy());
    assert(risk.set_limit({1,10,99},5));
    assert(risk.admit(1,intent).admission);
    assert(risk.bind_route(1,901,1,801));
    authority_checks=0;
    {
      runtime::HotPathIoScopeV1 owner_scope;
      assert(!ingress.validated_wal_cut());
      assert(risk.consume_fill(1,fill,ingress)==
             risk::ConsumeStatusV1::UnconfirmedFact);
    }
    assert(authority_checks==0 && risk.reserved_lots({1,10,99})==4);
    assert(ingress.validated_wal_cut());
    assert(risk.consume_fill(1,fill,ingress)==risk::ConsumeStatusV1::Applied);
    assert(risk.reserved_lots({1,10,99})==0);
  }
  {
    const auto ingress_path=dir/"changed-cut.gtw";
    execution::ExecutionIngressJournal ingress(ingress_path,stream);
    risk::QuantityRiskLedgerV1 risk;
    assert(ingress.healthy());
    assert(risk.set_limit({1,10,99},5));
    assert(risk.admit(1,intent).admission);
    assert(risk.bind_route(1,901,1,801));
    assert(ingress.append(fill).ack==execution::AckLevel::BusinessApplied);
    assert(ingress.validated_wal_cut());
    std::filesystem::resize_file(ingress_path,
        std::filesystem::file_size(ingress_path)-1);
    assert(!ingress.validated_wal_cut());
    assert(risk.consume_fill(1,fill,ingress)==
           risk::ConsumeStatusV1::UnconfirmedFact);
    assert(risk.reserved_lots({1,10,99})==4);
  }
  {
    const auto ingress_path=dir/"changed-during-consume.gtw";
    {
      execution::ExecutionIngressJournal original(ingress_path,stream);
      assert(original.healthy());
      assert(original.append(fill).ack==execution::AckLevel::BusinessApplied);
    }
    bool armed=false;
    int checks=0;
    execution::ExecutionIngressJournal ingress(ingress_path,stream,{},
        execution::IngressOpenMode::RecoverExisting,{},
        [&](const execution::TradeReportV1&) {
          if (armed && ++checks==2)
            std::filesystem::resize_file(ingress_path,
                std::filesystem::file_size(ingress_path)-1);
          return true;
        });
    risk::QuantityRiskLedgerV1 risk;
    assert(ingress.healthy());
    assert(risk.set_limit({1,10,99},5));
    assert(risk.admit(1,intent).admission);
    assert(risk.bind_route(1,901,1,801));
    armed=true;
    assert(risk.consume_fill(1,fill,ingress)==
           risk::ConsumeStatusV1::UnconfirmedFact);
    assert(checks==2 && risk.reserved_lots({1,10,99})==4);
  }
  {
    execution::ExecutionIngressJournal ingress(dir/"reverse.gtw",stream);
    oms::DurableReservationLedger oms(dir/"reverse.omj");
    risk::QuantityRiskLedgerV1 risk;
    assert(ingress.healthy() && oms.healthy());
    assert(risk.set_limit({1,10,99},5));
    const auto admission=risk.admit(1,intent);
    assert(admission.admission && admission.admission->token==1);
    assert(risk.bind_route(1,901,1,801));
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
    assert(oms.reserve_external(2,1,901,1,801,4)==oms::Status::Ok);
    assert(ingress.append(fill).ack==execution::AckLevel::BusinessApplied);
    assert(oms.apply_external_fill_v2(3,1,7,4001,801,500,4)==oms::Status::Ok);
    assert(risk.consume_fill(1,fill,ingress)==risk::ConsumeStatusV1::Applied);
    assert(risk.reserved_lots({1,10,99})==0);
    auto second=intent;
    second.intent_id=101;
    second.open_quantity_lots=5;
    assert(risk.admit(4,second).status==risk::AdmissionStatusV1::Accepted);
    assert(risk.reserved_lots({1,10,99})==5);
    const auto reverse=correction(execution::CorrectionKindV2::Reverse,900);
    assert(oms.reverse_external_fill_v2(5,1,7,4001,500,900,4)==
           oms::Status::Ok);
    auto fabricated=fill;
    fabricated.envelope.event_id=699;
    auto false_target=reverse;
    false_target.target_source_event_id=699;
    false_target.target_source_key.event_id=699;
    assert(risk.apply_correction(1,fabricated,stream,false_target,5)!=
           risk::RiskCorrectionStatusV1::Applied);
    auto false_epoch=stream;
    false_epoch.epoch=43;
    false_target=reverse;
    false_target.target_source_key.epoch=43;
    assert(risk.apply_correction(1,fill,false_epoch,false_target,5)!=
           risk::RiskCorrectionStatusV1::Applied);
    assert(risk.apply_correction(1,fill,stream,reverse,5)==
           risk::RiskCorrectionStatusV1::Applied);
    assert(risk.reserved_lots({1,10,99})==9);
    assert(risk.oms_consistent(oms));
    assert(risk.apply_correction(1,fill,stream,reverse,5)==
           risk::RiskCorrectionStatusV1::Replay);
    auto altered=fill;
    altered.order_id=902;
    assert(risk.apply_correction(1,altered,stream,reverse,5)!=
           risk::RiskCorrectionStatusV1::Replay);
    auto wrong_epoch=stream;
    wrong_epoch.epoch=43;
    assert(risk.apply_correction(1,fill,wrong_epoch,reverse,5)!=
           risk::RiskCorrectionStatusV1::Replay);
    auto next=intent;
    next.intent_id=102;
    next.open_quantity_lots=1;
    assert(risk.admit(6,next).status==risk::AdmissionStatusV1::LimitExceeded);
    assert(risk.admit(4,second).status==risk::AdmissionStatusV1::Replay);
    auto conflict=reverse;
    conflict.target.execution_id=501;
    assert(risk.apply_correction(1,fill,stream,conflict,5)==
           risk::RiskCorrectionStatusV1::IdempotencyConflict);
  }
  {
    execution::ExecutionIngressJournal ingress(dir/"replace.gtw",stream);
    oms::DurableReservationLedger oms(dir/"replace.omj");
    risk::QuantityRiskLedgerV1 risk;
    assert(risk.set_limit({1,10,99},5));
    assert(risk.admit(1,intent).admission);
    assert(risk.bind_route(1,901,1,801));
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
    assert(oms.reserve_external(2,1,901,1,801,4)==oms::Status::Ok);
    assert(ingress.append(fill).ack==execution::AckLevel::BusinessApplied);
    assert(oms.apply_external_fill_v2(3,1,7,4001,801,500,4)==oms::Status::Ok);
    assert(risk.consume_fill(1,fill,ingress)==risk::ConsumeStatusV1::Applied);
    auto replace=correction(execution::CorrectionKindV2::Replace,901);
    replace.replacement=contracts::ReplacementTradeV2{
        10,99,contracts::Side::Buy,901,1,2,100};
    assert(oms.replace_external_fill_v2(4,1,7,4001,500,901,4,90,
                                        *replace.replacement)==oms::Status::Ok);
    assert(risk.apply_correction(1,fill,stream,replace,4)==
           risk::RiskCorrectionStatusV1::Applied);
    assert(risk.reserved_lots({1,10,99})==2);
    assert(risk.oms_consistent(oms));
    auto changed=replace;
    changed.correction_id=902;
    changed.replacement->account_id=11;
    assert(risk.apply_correction(1,fill,stream,changed,4)!=
           risk::RiskCorrectionStatusV1::Applied);
  }
  {
    execution::ExecutionIngressJournal ingress(dir/"cancelled.gtw",stream);
    oms::DurableReservationLedger oms(dir/"cancelled.omj");
    risk::QuantityRiskLedgerV1 risk;
    auto partial=fill;
    partial.quantity_lots=2;
    assert(risk.set_limit({1,10,99},5));
    assert(risk.admit(1,intent).admission);
    assert(risk.bind_route(1,901,1,801));
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
    assert(oms.reserve_external(2,1,901,1,801,4)==oms::Status::Ok);
    assert(ingress.append(partial).ack==execution::AckLevel::BusinessApplied);
    assert(oms.apply_external_fill_v2(3,1,7,4001,801,500,2)==oms::Status::Ok);
    assert(risk.consume_fill(1,partial,ingress)==risk::ConsumeStatusV1::Applied);
    const contracts::ExternalCancelConfirmedV1 cancel{
        {702,1,7,90,2,100,70,1},7,4001,8001,4,
        10,901,1,801,99,contracts::Side::Buy,2};
    assert(oms.request_cancel_external(4,1,801)==oms::Status::Ok);
    assert(oms.confirm_cancel_external_v2(5,cancel)==oms::Status::Ok);
    assert(risk.transfer_cancel(1,cancel)==risk::CancelStatusV1::Applied);
    assert(risk.oms_consistent(oms));
    auto second=intent;
    second.intent_id=102;
    second.open_quantity_lots=3;
    assert(risk.admit(6,second).status==risk::AdmissionStatusV1::Accepted);
    const auto reverse=correction(execution::CorrectionKindV2::Reverse,903);
    assert(oms.reverse_external_fill_v2(7,1,7,4001,500,903,2)==
           oms::Status::Ok);
    assert(risk.apply_correction(1,partial,stream,reverse,7)==
           risk::RiskCorrectionStatusV1::Applied);
    assert(risk.reserved_lots({1,10,99})==7);
    assert(risk.oms_consistent(oms));
    auto next=intent;
    next.intent_id=103;
    next.open_quantity_lots=1;
    assert(risk.admit(8,next).status==risk::AdmissionStatusV1::LimitExceeded);
  }
  {
    execution::ExecutionIngressJournal ingress(dir/"increase.gtw",stream);
    oms::DurableReservationLedger oms(dir/"increase.omj");
    risk::QuantityRiskLedgerV1 risk;
    auto partial=fill;
    partial.quantity_lots=2;
    assert(risk.set_limit({1,10,99},5));
    assert(risk.admit(1,intent).admission);
    assert(risk.bind_route(1,901,1,801));
    assert(oms.add({1,901,1,10,7,99,4,contracts::Side::Buy})==oms::Status::Ok);
    assert(oms.reserve_external(2,1,901,1,801,4)==oms::Status::Ok);
    assert(ingress.append(partial).ack==execution::AckLevel::BusinessApplied);
    assert(oms.apply_external_fill_v2(3,1,7,4001,801,500,2)==oms::Status::Ok);
    assert(risk.consume_fill(1,partial,ingress)==risk::ConsumeStatusV1::Applied);
    auto replace=correction(execution::CorrectionKindV2::Replace,904);
    replace.replacement=contracts::ReplacementTradeV2{
        10,99,contracts::Side::Buy,901,1,3,90};
    assert(oms.replace_external_fill_v2(4,1,7,4001,500,904,2,90,
                                        *replace.replacement)==oms::Status::Ok);
    assert(risk.apply_correction(1,partial,stream,replace,4)==
           risk::RiskCorrectionStatusV1::Applied);
    assert(risk.reserved_lots({1,10,99})==1);
    assert(risk.oms_consistent(oms));
  }
  fs::remove_all(dir);
}
